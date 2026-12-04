#include "domain/HistoryStore.h"
#include "domain/PortableMatch.h"
#include "ui/PlaylistView.h"
#include "ui/ReadFailureBanner.h"

#include "core/MediaRef.h"
#include "db/PlaylistDatabase.h"
#include "db/Database.h"
#include "domain/DomainCommands.h"
#include "runtime/CoreClient.h"
#include "runtime/LocalCatalogue.h"
#include "runtime/LibraryReader.h"
#include "runtime/LibraryWriter.h"
#include "ui/AsyncUiWork.h"
#include <QSignalBlocker>
#include "ui/DenseTableDelegate.h"
#include "ui/HeaderLabelStyle.h"
#include "ui/NavigableTableView.h"
#include "ui/NeighborColumnResizer.h"
#include "ui/OverlayScrollBar.h"
#include "ui/PanelSearchBar.h"
#include "ui/PanelBorderStyle.h"
#include "ui/ResponsiveColumnLayout.h"
#include "ui/ResponsiveColumnOptionsDialog.h"
#include "ui/RowHeightWheel.h"
#include "ui/RowReorderSupport.h"
#include "ui/SelectionColors.h"
#include "ui/StarRating.h"
#include "ui/StarRatingDelegate.h"
#include "ui/SplitterPersistence.h"
#include "ui/TrackClipboard.h"
#include "ui/TrackMenuSections.h"

#include <QAbstractTableModel>
#include <QActionGroup>
#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QFile>
#include <QFileDialog>
#include <QProgressDialog>
#include <QFormLayout>
#include <QFont>
#include <QFrame>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QItemSelection>
#include <QTimer>
#include <QItemSelectionModel>
#include <QSet>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileInfo>
#include <QKeyEvent>
#include <QMimeData>
#include <QUrl>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QScrollBar>
#include <QMessageBox>
#include <QPushButton>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QSignalBlocker>
#include <QSplitter>
#include <QStyleOptionViewItem>
#include <QTextStream>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>
#include <memory>
#include <utility>

namespace {
using namespace muzaiten::domain;

constexpr HeaderViewStyle kTableHeaderStyle{
    HeaderLabelStyle{QFont::Normal, true, HeaderLabelTone::Muted, 0.20},
    false,
};

QString statusLabel(PlaylistItemStatus status)
{
    switch (status) {
    case PlaylistItemStatus::Matched:     return QString();
    case PlaylistItemStatus::Missing:     return QStringLiteral("missing");
    case PlaylistItemStatus::Pending:     return QStringLiteral("pending");
    case PlaylistItemStatus::MultiMatch:  return QStringLiteral("multi");
    case PlaylistItemStatus::Approximate: return QStringLiteral("approx");
    }
    return QString();
}

bool isPlayablePlaylistItem(const PlaylistItem &item)
{
    return !item.trackPath.isEmpty()
        && (item.status == PlaylistItemStatus::Matched || item.status == PlaylistItemStatus::Approximate);
}

QString joinedPaths(const QStringList &paths)
{
    return paths.join(QLatin1Char('\n'));
}

class PlaylistItemTableView final : public NavigableTableView {
public:
    using NavigableTableView::NavigableTableView;

    void setCurrentPlayingRow(int row)
    {
        if (m_currentPlayingRow == row) {
            return;
        }
        m_currentPlayingRow = row;
        viewport()->update();
    }

protected:
    void paintEvent(QPaintEvent *event) override
    {
        NavigableTableView::paintEvent(event);
        if (model() == nullptr || m_currentPlayingRow < 0 || m_currentPlayingRow >= model()->rowCount()) {
            return;
        }

        const int y = rowViewportPosition(m_currentPlayingRow);
        const int h = rowHeight(m_currentPlayingRow);
        if (h <= 0 || y + h <= 0 || y >= viewport()->height()) {
            return;
        }

        QPainter painter(viewport());
        painter.fillRect(QRect(0, y, 3, h), palette().color(QPalette::Highlight));
    }

private:
    int m_currentPlayingRow = -1;
};

QString durationText(qint64 ms)
{
    if (ms <= 0) {
        return QString();
    }
    const qint64 totalSeconds = ms / 1000;
    return QStringLiteral("%1:%2")
        .arg(totalSeconds / 60)
        .arg(totalSeconds % 60, 2, 10, QLatin1Char('0'));
}

enum PlaylistItemColumn {
    OrdinalColumn,
    TitleColumn,
    ArtistColumn,
    AlbumColumn,
    LengthColumn,
    RatingColumn,
    PlaylistItemColumnCount,
};

constexpr int PlaylistIdRole = Qt::UserRole;
constexpr int PlaylistNameRole = Qt::UserRole + 1;
constexpr int PlaylistItemCountRole = Qt::UserRole + 2;
constexpr int PlaylistCreatedAtRole = Qt::UserRole + 3;
constexpr int PlaylistShowCreatedRole = Qt::UserRole + 4;
constexpr int PlaylistListActiveRole = Qt::UserRole + 5;
constexpr int PlaylistKindRole = Qt::UserRole + 6;
constexpr int QueueSnapshotIdRole = Qt::UserRole + 7;
constexpr int PlaylistMetaRole = Qt::UserRole + 8;
constexpr int PlaylistSeparatorRole = Qt::UserRole + 9;
constexpr int PlaylistUpdatedAtRole = Qt::UserRole + 10;
constexpr int PlaylistSpacerRole = Qt::UserRole + 11;
constexpr int PlaylistImportingRole = Qt::UserRole + 12;  // background drop-import in progress
constexpr int PlaylistGroupRole = Qt::UserRole + 13;      // saved-queue fold group key

enum PlaylistItemRoles {
    ItemIdRole = Qt::UserRole,
    HoverRatingRole = Qt::UserRole + 2,
    PlaylistItemIdentityRole = TableViewState::IdentityRole,
};

struct PlaylistColumnSpec {
    int index;
    const char *key;
    const char *label;
    int preferredWidth;
    int minWidth;
    ResponsiveColumnPriority priority;
    bool absorber = false;
};

constexpr PlaylistColumnSpec playlistColumns[] = {
    {OrdinalColumn, "#",      "#",      48, 38, ResponsiveColumnPriority::Keep},
    {TitleColumn,   "title",  "Title", 1115, 120, ResponsiveColumnPriority::Keep, true},
    {ArtistColumn,  "artist", "Artist", 190, 100, ResponsiveColumnPriority::Normal},
    {AlbumColumn,   "album",  "Album", 220, 100, ResponsiveColumnPriority::Normal},
    {LengthColumn,  "length", "Length",  76,  64, ResponsiveColumnPriority::HideEarly},
    {RatingColumn,  "rating", "Rating",  96,  56, ResponsiveColumnPriority::Normal},
};

int minWidthForPlaylistItemColumn(int column)
{
    for (const PlaylistColumnSpec &spec : playlistColumns) {
        if (spec.index == column) {
            return spec.minWidth;
        }
    }
    return 40;
}

QVector<ResponsiveColumnSpec> playlistResponsiveSpecs()
{
    QVector<ResponsiveColumnSpec> specs;
    for (const PlaylistColumnSpec &spec : playlistColumns) {
        specs.push_back({spec.index,
                         QString::fromLatin1(spec.key),
                         spec.preferredWidth,
                         spec.minWidth,
                         spec.priority,
                         spec.absorber});
    }
    return specs;
}

QSet<QString> defaultPlaylistVisibleColumns()
{
    return {QStringLiteral("#"),
            QStringLiteral("title"),
            QStringLiteral("artist"),
            QStringLiteral("album"),
            QStringLiteral("length")};
}

QVector<ResponsiveColumnOption> playlistResponsiveOptions()
{
    QVector<ResponsiveColumnOption> options;
    for (const PlaylistColumnSpec &spec : playlistColumns) {
        options.push_back({QString::fromLatin1(spec.key), QString::fromLatin1(spec.label)});
    }
    return options;
}

QString priorityLabel(ResponsiveColumnPriority priority)
{
    switch (priority) {
    case ResponsiveColumnPriority::Keep:
        return QStringLiteral("Keep");
    case ResponsiveColumnPriority::Normal:
        return QStringLiteral("Hide later");
    case ResponsiveColumnPriority::HideEarly:
        return QStringLiteral("Hide early");
    }
    return QStringLiteral("Hide later");
}

QString sortKeyToString(PlaylistView::SortKey key)
{
    switch (key) {
    case PlaylistView::SortKey::Ordinal: return QStringLiteral("ordinal");
    case PlaylistView::SortKey::AddedAt: return QStringLiteral("addedAt");
    case PlaylistView::SortKey::Title: return QStringLiteral("title");
    case PlaylistView::SortKey::Artist: return QStringLiteral("artist");
    case PlaylistView::SortKey::Album: return QStringLiteral("album");
    case PlaylistView::SortKey::Duration: return QStringLiteral("duration");
    case PlaylistView::SortKey::Rating: return QStringLiteral("rating");
    }
    return QStringLiteral("ordinal");
}

PlaylistView::SortKey sortKeyFromString(const QString &value)
{
    if (value == QStringLiteral("addedAt")) return PlaylistView::SortKey::AddedAt;
    if (value == QStringLiteral("title")) return PlaylistView::SortKey::Title;
    if (value == QStringLiteral("artist")) return PlaylistView::SortKey::Artist;
    if (value == QStringLiteral("album")) return PlaylistView::SortKey::Album;
    if (value == QStringLiteral("duration")) return PlaylistView::SortKey::Duration;
    if (value == QStringLiteral("rating")) return PlaylistView::SortKey::Rating;
    return PlaylistView::SortKey::Ordinal;
}

QString selectorMetadataToString(PlaylistView::SelectorMetadata metadata)
{
    switch (metadata) {
    case PlaylistView::SelectorMetadata::CreatedAt:
        return QStringLiteral("createdAt");
    case PlaylistView::SelectorMetadata::UpdatedAt:
        return QStringLiteral("updatedAt");
    case PlaylistView::SelectorMetadata::Comment:
        return QStringLiteral("comment");
    case PlaylistView::SelectorMetadata::None:
        break;
    }
    return QStringLiteral("none");
}

PlaylistView::SelectorMetadata selectorMetadataFromString(const QString &value)
{
    if (value == QStringLiteral("updatedAt")) {
        return PlaylistView::SelectorMetadata::UpdatedAt;
    }
    if (value == QStringLiteral("comment")) {
        return PlaylistView::SelectorMetadata::Comment;
    }
    if (value == QStringLiteral("none")) {
        return PlaylistView::SelectorMetadata::None;
    }
    return PlaylistView::SelectorMetadata::CreatedAt;
}

QString defaultTimestampFormat()
{
    return QStringLiteral("yyyy-MM-dd'T'HH:mm:ss");
}

QString timestampMetadata(qint64 timestamp, const QString &format)
{
    if (timestamp <= 0) {
        return {};
    }
    const QString effectiveFormat = format.trimmed().isEmpty() ? defaultTimestampFormat() : format.trimmed();
    return QDateTime::fromSecsSinceEpoch(timestamp).toString(effectiveFormat);
}

int nextSelectablePlaylistRow(QListWidget *list, int row, int direction)
{
    if (list == nullptr || list->count() <= 0) {
        return -1;
    }
    row = std::clamp(row, 0, list->count() - 1);
    while (row >= 0 && row < list->count()) {
        const QListWidgetItem *item = list->item(row);
        if (item != nullptr && !item->isHidden() && item->flags().testFlag(Qt::ItemIsSelectable)) {
            return row;
        }
        row += direction < 0 ? -1 : 1;
    }
    return std::clamp(row, 0, list->count() - 1);
}

// Selector fold groups, keyed for persistence in the view settings JSON.
QString queueGroupKey(SavedQueuePlaylistEntry::Kind kind)
{
    switch (kind) {
    case SavedQueuePlaylistEntry::Kind::Manual: return QStringLiteral("manual");
    case SavedQueuePlaylistEntry::Kind::Auto:   return QStringLiteral("auto");
    case SavedQueuePlaylistEntry::Kind::Radio:  return QStringLiteral("radio");
    }
    return QStringLiteral("manual");
}

QString queueGroupHeaderText(const QString &title, int count, bool folded)
{
    return QStringLiteral("%1 %2 (%3)")
        .arg(folded ? QStringLiteral("▸") : QStringLiteral("▾"), title)
        .arg(count);
}

// Splitter layout policy for the playlist list vs. item table. The default
// left-pane width (269px) is tuned to fit a typical playlist name plus its
// item-count badge without wasting half the view, which is what Qt hands out
// by default to a stretch-1 vs stretch-3 splitter. Stability minimums mirror
// the main-view splitters: only sane distributions are persisted or restored,
// so a tiny window or a pre-layout setSizes() can never corrupt the saved
// layout. The right pane just needs to keep the table columns legible.
constexpr int kPlaylistListDefaultWidth = 269;
constexpr int kPlaylistListMinimumWidth = 180;
constexpr int kPlaylistItemTableMinimumWidth = 360;
constexpr int kPlaylistSplitterMinimumTotal = 600;

bool playlistItemMatchesRating(const PlaylistItem &item, const QString &path, const QString &recordingSubject)
{
    if (!recordingSubject.isEmpty()) {
        if (item.recordingId == recordingSubject) return true;
        if (item.localCatalogue
            && (item.localCatalogue->recording == recordingSubject
                || item.localCatalogue->canonicalRecording == recordingSubject
                || item.localCatalogue->observedRecording == recordingSubject))
            return true;
        if (!item.recordingId.isEmpty() || item.localCatalogue || isExtensionMedia(item.trackPath))
            return false;
    }
    return !path.isEmpty() && item.trackPath == path;
}

} // namespace

class PlaylistListDelegate final : public QStyledItemDelegate {
public:
    explicit PlaylistListDelegate(QObject *parent = nullptr)
        : QStyledItemDelegate(parent)
    {
    }

    // Rotation phase for the import spinner, advanced by PlaylistView's timer.
    void setSpinnerAngle(int angle) { m_spinnerAngle = angle; }

    QSize sizeHint(const QStyleOptionViewItem &, const QModelIndex &index) const override
    {
        if (index.data(PlaylistSpacerRole).toBool()) {
            return index.data(Qt::SizeHintRole).toSize().isValid()
                ? index.data(Qt::SizeHintRole).toSize()
                : QSize(160, 0);
        }
        if (index.data(PlaylistSeparatorRole).toBool()) {
            return QSize(160, 20);
        }
        return index.data(Qt::SizeHintRole).toSize().isValid()
            ? index.data(Qt::SizeHintRole).toSize()
            : QSize(160, 22);
    }

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        QStyleOptionViewItem opt(option);
        initStyleOption(&opt, index);
        opt.text.clear();

        if (index.data(PlaylistSpacerRole).toBool()) {
            painter->fillRect(opt.rect, opt.palette.color(QPalette::Base));
            return;
        }

        if (index.data(PlaylistSeparatorRole).toBool()) {
            painter->fillRect(opt.rect, opt.palette.color(QPalette::Base));
            const QRect lineRect = option.rect.adjusted(8, 0, -8, 0);
            const int centerY = lineRect.center().y();
            const QString label = index.data(PlaylistNameRole).toString();
            const int labelWidth = option.fontMetrics.horizontalAdvance(label) + 12;
            QRect labelRect = lineRect;
            labelRect.setWidth(std::min(labelWidth, lineRect.width()));
            QRect leftLine = lineRect;
            leftLine.setLeft(labelRect.right() + 6);

            painter->save();
            painter->setPen(option.palette.color(QPalette::Mid));
            painter->drawLine(leftLine.left(), centerY, lineRect.right(), centerY);
            painter->setPen(option.palette.color(QPalette::Disabled, QPalette::Text));
            painter->drawText(labelRect, Qt::AlignLeft | Qt::AlignVCenter,
                              option.fontMetrics.elidedText(label, Qt::ElideRight, labelRect.width()));
            painter->restore();
            return;
        }

        const bool selected = opt.state & QStyle::State_Selected;
        const bool hovered = opt.state & QStyle::State_MouseOver;
        const bool activePane = index.data(PlaylistListActiveRole).toBool();
        if (selected) {
            if (activePane) {
                painter->fillRect(opt.rect, opt.palette.color(QPalette::Highlight));
            } else {
                const QColor dim = SelectionColors::dimmedHighlight(opt.palette.color(QPalette::Base),
                                                                    opt.palette.color(QPalette::Highlight));
                painter->fillRect(opt.rect, dim);
            }
        } else if (hovered) {
            QColor hover = opt.palette.color(QPalette::Highlight);
            hover.setAlpha(34);
            painter->fillRect(opt.rect, hover);
        } else if (index.row() % 2 == 1) {
            painter->fillRect(opt.rect, opt.palette.color(QPalette::AlternateBase));
        } else {
            painter->fillRect(opt.rect, opt.palette.color(QPalette::Base));
        }

        const QRect textRect = option.rect.adjusted(6, 0, -6, 0);
        const QString name = index.data(PlaylistNameRole).toString();
        const QString count = QString::number(index.data(PlaylistItemCountRole).toInt());
        const QString meta = index.data(PlaylistMetaRole).toString();
        const bool showDate = index.data(PlaylistShowCreatedRole).toBool();
        const qint64 createdAt = index.data(PlaylistCreatedAtRole).toLongLong();
        Q_UNUSED(showDate);
        Q_UNUSED(createdAt);
        const QString detail = meta;

        const QColor primary = option.palette.color(selected && activePane ? QPalette::HighlightedText : QPalette::Text);
        const QColor secondary = selected ? primary : option.palette.color(QPalette::Disabled, QPalette::Text);
        const bool importing = index.data(PlaylistImportingRole).toBool();
        const int countWidth = option.fontMetrics.horizontalAdvance(count) + 8;
        // A spinner sits just left of the count while this playlist is still filling.
        const int spinnerSize = importing ? std::min(12, textRect.height() - 6) : 0;
        const int spinnerGap = importing ? 5 : 0;
        QRect nameRect = textRect;
        nameRect.setRight(textRect.right() - countWidth - spinnerSize - spinnerGap);

        painter->save();
        painter->setPen(secondary);
        painter->drawText(textRect, Qt::AlignRight | Qt::AlignVCenter, count);
        if (importing && spinnerSize > 0) {
            const int sx = textRect.right() - countWidth - spinnerSize;
            const int sy = textRect.center().y() - spinnerSize / 2;
            const QRect arcRect(sx, sy, spinnerSize, spinnerSize);
            painter->save();
            painter->setRenderHint(QPainter::Antialiasing, true);
            QColor arc = selected ? primary : option.palette.color(QPalette::Highlight);
            QPen pen(arc, 2);
            pen.setCapStyle(Qt::RoundCap);
            painter->setPen(pen);
            // A 270° arc whose start sweeps with m_spinnerAngle reads as a spinner.
            painter->drawArc(arcRect, -m_spinnerAngle * 16, 270 * 16);
            painter->restore();
        }
        painter->setPen(primary);
        if (detail.isEmpty()) {
            painter->drawText(nameRect, Qt::AlignLeft | Qt::AlignVCenter,
                              option.fontMetrics.elidedText(name, Qt::ElideRight, nameRect.width()));
        } else {
            QRect top = nameRect;
            top.setBottom(nameRect.center().y());
            QRect bottom = nameRect;
            bottom.setTop(nameRect.center().y());
            painter->drawText(top, Qt::AlignLeft | Qt::AlignVCenter,
                              option.fontMetrics.elidedText(name, Qt::ElideRight, top.width()));
            painter->setPen(secondary);
            painter->drawText(bottom, Qt::AlignLeft | Qt::AlignVCenter,
                              option.fontMetrics.elidedText(detail, Qt::ElideRight, bottom.width()));
        }
        painter->restore();
    }

private:
    int m_spinnerAngle = 0;
};

class PlaylistItemTableModel final : public QAbstractTableModel {
public:
    explicit PlaylistItemTableModel(QObject *parent = nullptr)
        : QAbstractTableModel(parent)
    {
    }

    int rowCount(const QModelIndex &parent = {}) const override
    {
        return parent.isValid() ? 0 : static_cast<int>(m_rows.size());
    }

    int columnCount(const QModelIndex &parent = {}) const override
    {
        return parent.isValid() ? 0 : PlaylistItemColumnCount;
    }

    QVariant data(const QModelIndex &index, int role) const override
    {
        if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size()) {
            return {};
        }

        const PlaylistItem &item = m_rows.at(index.row());
        if (role == PlaylistItemIdentityRole) {
            if (!item.occurrenceId.isEmpty()) return item.occurrenceId;
            return item.id > 0
                ? QStringLiteral("item:%1").arg(item.id)
                : QStringLiteral("saved:%1").arg(item.ordinal);
        }
        if (role == ItemIdRole) {
            if (index.column() == RatingColumn) {
                return item.effectiveRating0To100;
            }
            return item.id;
        }
        if (role == HoverRatingRole && index.column() == RatingColumn) {
            return m_hoverRatings.value(index.row(), StarRating::unset);
        }
        if (role == Qt::EditRole && index.column() == RatingColumn) {
            return item.effectiveRating0To100;
        }
        if (role == Qt::FontRole && item.status != PlaylistItemStatus::Matched) {
            QFont font;
            font.setItalic(true);
            return font;
        }
        const bool routeBlocked = item.routeIssue.kind != ListingRouteFailure::Kind::None;
        if (role == TrackTableRoles::MutedTextRole) return routeBlocked;
        if (role == Qt::ForegroundRole && routeBlocked)
            return QApplication::palette().color(QPalette::Disabled, QPalette::Text);
        if (role == Qt::ForegroundRole) {
            // Tint rows that need manual attention; keep Matched at the default
            // colour. The bracketed status text and italic (FontRole) are unchanged.
            switch (item.status) {
            case PlaylistItemStatus::Missing:     return QColor(180, 48, 48);   // strong red
            case PlaylistItemStatus::Pending:     return QColor(200, 110, 110); // pink-ish red, weaker
            case PlaylistItemStatus::MultiMatch:  return QColor(190, 150, 30);  // yellow/gold
            case PlaylistItemStatus::Approximate: return QColor(210, 120, 40);  // amber
            case PlaylistItemStatus::Matched:     break;
            }
        }
        if (role == Qt::TextAlignmentRole) {
            return index.column() == OrdinalColumn || index.column() == LengthColumn
                ? QVariant(Qt::AlignRight | Qt::AlignVCenter)
                : QVariant(Qt::AlignLeft | Qt::AlignVCenter);
        }
        if (role == Qt::ToolTipRole) {
            // Surface the original imported string (kept even after a match/replace)
            // alongside any free-form comment.
            QStringList parts;
            if (index.column() == RatingColumn && !item.occurrenceId.isEmpty() && item.effectiveRating0To100 >= 0)
                parts << StarRating::exactText(item.effectiveRating0To100);
            if (item.routeIssue.kind != ListingRouteFailure::Kind::None && !item.routeIssue.message.isEmpty()) {
                parts << item.routeIssue.message;
            }
            if (!item.sourceText.isEmpty()) {
                parts << QStringLiteral("Imported as: %1").arg(item.sourceText);
            }
            if (!item.comment.isEmpty()) {
                parts << item.comment;
            }
            return parts.isEmpty() ? QVariant() : parts.join(QLatin1Char('\n'));
        }
        if (role != Qt::DisplayRole) {
            return {};
        }

        switch (index.column()) {
        case OrdinalColumn:
            return item.status == PlaylistItemStatus::Missing ? QStringLiteral("×") : QString::number(item.ordinal + 1);
        case TitleColumn: {
            if (routeBlocked) return QStringLiteral("⊘ %1").arg(item.titleSnapshot);
            const QString status = statusLabel(item.status);
            const QString title = item.status == PlaylistItemStatus::Missing
                ? QStringLiteral("× %1").arg(item.titleSnapshot)
                : item.titleSnapshot;
            return status.isEmpty()
                ? title
                : QStringLiteral("%1  [%2]").arg(title, status);
        }
        case ArtistColumn:
            return item.artistSnapshot;
        case AlbumColumn:
            return item.albumSnapshot;
        case LengthColumn:
            return durationText(item.durationMs);
        case RatingColumn:
            return item.effectiveRating0To100;
        default:
            return {};
        }
    }

    bool setData(const QModelIndex &index, const QVariant &value, int role) override
    {
        if (!index.isValid() || index.column() != RatingColumn || index.row() < 0 || index.row() >= m_rows.size()) {
            return false;
        }
        if (role == HoverRatingRole) {
            m_hoverRatings[index.row()] = value.toInt();
            emit dataChanged(index, index, {HoverRatingRole});
            return true;
        }
        if (role == Qt::EditRole) {
            m_rows[index.row()].effectiveRating0To100 = value.toInt();
            emit dataChanged(index, index, {Qt::DisplayRole, ItemIdRole, Qt::EditRole});
            return true;
        }
        return false;
    }

    Qt::ItemFlags flags(const QModelIndex &index) const override
    {
        if (index.isValid()) {
            return Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsDragEnabled;
        }
        return Qt::ItemIsEnabled | Qt::ItemIsDropEnabled;
    }

    Qt::DropActions supportedDropActions() const override
    {
        return Qt::MoveAction;
    }

    QStringList mimeTypes() const override
    {
        return {QString::fromLatin1(RowReorder::playlistMimeType)};
    }

    // Drag source only — NavigableTableView's reorder support performs the drop
    // and emits rowsReorderRequested with these rows (see PlaylistView wiring).
    QMimeData *mimeData(const QModelIndexList &indexes) const override
    {
        return RowReorder::encode(QString::fromLatin1(RowReorder::playlistMimeType),
                                  RowReorder::rowsFromIndexes(indexes));
    }

    QVariant headerData(int section, Qt::Orientation orientation, int role) const override
    {
        if (orientation != Qt::Horizontal) {
            return {};
        }
        if (const QVariant styleData = headerLabelStyleData(role, kTableHeaderStyle.labels); styleData.isValid()) {
            return styleData;
        }
        if (role != Qt::DisplayRole) {
            return {};
        }
        switch (section) {
        case OrdinalColumn: return QStringLiteral("#");
        case TitleColumn: return QStringLiteral("Title");
        case ArtistColumn: return QStringLiteral("Artist");
        case AlbumColumn: return QStringLiteral("Album");
        case LengthColumn: return QStringLiteral("Length");
        case RatingColumn: return QStringLiteral("Rating");
        default: return {};
        }
    }

    void setItems(const QVector<PlaylistItem> &rows)
    {
        beginResetModel();
        m_rows = rows;
        m_hoverRatings.fill(StarRating::unset, m_rows.size());
        endResetModel();
    }

    void updateRatingForTrack(const QString &path, int effectiveRating0To100, const QString &recordingSubject = {},
                              bool revertToFileTag = false)
    {
        if (path.isEmpty() && recordingSubject.isEmpty()) {
            return;
        }
        for (int row = 0; row < m_rows.size(); ++row) {
            if (!playlistItemMatchesRating(m_rows.at(row), path, recordingSubject)) {
                continue;
            }
            m_rows[row].effectiveRating0To100 = revertToFileTag
                ? m_rows.at(row).fileRating0To100
                : effectiveRating0To100;
            const QModelIndex rating = index(row, RatingColumn);
            emit dataChanged(rating, rating, {Qt::DisplayRole, ItemIdRole, Qt::EditRole});
        }
    }

    const PlaylistItem *itemAt(int row) const
    {
        if (row < 0 || row >= m_rows.size()) {
            return nullptr;
        }
        return &m_rows.at(row);
    }

private:
    QVector<PlaylistItem> m_rows;
    QVector<int> m_hoverRatings;
};

PlaylistView::PlaylistView(QWidget *parent)
    : QWidget(parent)
{
    setAcceptDrops(true);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);

    m_header = new QLabel(this);
    m_header->setObjectName(QStringLiteral("PlaylistHeader"));
    m_header->setContentsMargins(8, 4, 8, 4);
    layout->addWidget(m_header);

    m_failureBanner = new ReadFailureBanner(this);
    m_failureBanner->setObjectName(QStringLiteral("PlaylistReadFailureBanner"));
    connect(m_failureBanner, &ReadFailureBanner::retryRequested, this, [this]() {
        if (m_failedScope == FailedScope::Playlists) {
            reloadPlaylists();
        } else {
            reloadItems();
        }
    });
    layout->addWidget(m_failureBanner);

    m_splitter = new QSplitter(Qt::Horizontal, this);
    m_splitter->setObjectName(QStringLiteral("PlaylistFrame"));
    layout->addWidget(m_splitter, 1);

    m_search = new PanelSearchBar(this);
    m_search->setLabel(QStringLiteral("Playlist"));
    PanelSearchBar::Providers searchProviders;
    searchProviders.documents = [this] { return searchDocuments(); };
    searchProviders.rowCount = [this] { return m_itemModel != nullptr ? m_itemModel->rowCount() : 0; };
    searchProviders.currentRow = [this] { return currentItemRow(); };
    searchProviders.setCurrentRow = [this](int row) { setCurrentItemRow(row); };
    searchProviders.focusList = [this] { m_itemTable->setFocus(); };
    m_search->setProviders(searchProviders);
    layout->addWidget(m_search);

    m_playlistList = new QListWidget(m_splitter);
    m_playlistList->setObjectName(QStringLiteral("PlaylistList"));
    m_playlistList->setFrameShape(QFrame::NoFrame);
    // Extended selection so several playlists/saved queues can be deleted or
    // enqueued in one go; plain j/k navigation still collapses to one row.
    m_playlistList->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_playlistList->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_playlistList->setItemDelegate(new PlaylistListDelegate(this));
    // Drives the selector spinner while a background drop-import is filling a
    // placeholder; only runs while m_importingPlaylists is non-empty.
    m_spinnerTimer = new QTimer(this);
    m_spinnerTimer->setInterval(80);
    connect(m_spinnerTimer, &QTimer::timeout, this, [this]() {
        m_spinnerAngle = (m_spinnerAngle + 30) % 360;
        // The selector delegate is always the PlaylistListDelegate set in the ctor.
        static_cast<PlaylistListDelegate *>(m_playlistList->itemDelegate())->setSpinnerAngle(m_spinnerAngle);
        m_playlistList->viewport()->update();
    });
    m_playlistList->setWordWrap(true);
    m_playlistList->setContextMenuPolicy(Qt::CustomContextMenu);
    m_playlistList->installEventFilter(this);
    m_playlistList->viewport()->installEventFilter(this);
    OverlayScrollBar::install(m_playlistList);

    m_itemModel = new PlaylistItemTableModel(this);
    m_itemTable = new PlaylistItemTableView(m_splitter);
    m_itemTable->setObjectName(QStringLiteral("PlaylistItemTable"));
    m_itemTable->setModel(m_itemModel);
    m_itemTable->enableRowReorder(QString::fromLatin1(RowReorder::playlistMimeType));
    connect(m_itemTable, &NavigableTableView::rowsReorderRequested, this,
            &PlaylistView::moveItemsToIndex);
    m_itemTable->setItemDelegate(new DenseTableDelegate(this));
    m_ratingDelegate = new StarRatingDelegate(this);
    m_itemTable->setItemDelegateForColumn(RatingColumn, m_ratingDelegate);
    m_itemTable->verticalHeader()->setVisible(false);
    m_itemTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_itemTable->setAlternatingRowColors(true);
    m_itemTable->setShowGrid(false);
    m_itemTable->setWordWrap(false);
    m_itemTable->horizontalHeader()->setStretchLastSection(false);
    m_itemTable->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    m_itemTable->horizontalHeader()->setSectionsMovable(true);
    m_itemTable->horizontalHeader()->setFixedHeight(20);
    m_itemTable->horizontalHeader()->setMinimumSectionSize(8);
    m_itemTable->horizontalHeader()->setContextMenuPolicy(Qt::CustomContextMenu);
    applyHeaderViewStyle(m_itemTable->horizontalHeader(), kTableHeaderStyle);
    m_itemTable->verticalHeader()->setDefaultSectionSize(20);
    m_itemTable->verticalHeader()->setMinimumSectionSize(18);
    m_itemTable->setContextMenuPolicy(Qt::CustomContextMenu);
    m_itemTable->setMouseTracking(true);
    m_itemTable->installEventFilter(this);
    m_itemTable->viewport()->setMouseTracking(true);
    m_itemTable->viewport()->installEventFilter(this);
    OverlayScrollBar::install(m_itemTable);

    // Stretch policy mirrors the main-view root splitter: the playlist list
    // (pane 0) has stretch 0 so it keeps a fixed width and never absorbs a
    // window resize or a post-restoreGeometry redistribution, while the item
    // table (pane 1) has stretch 1 and takes all extra space — its Title column
    // is the responsive absorber, so resizes land there, not on the sidebar.
    // A proportional stretch (e.g. 1:3) is what made the sidebar creep wider on
    // every tray hide/show and grow percentage-style past a viewport width.
    m_splitter->setStretchFactor(0, 0);
    m_splitter->setStretchFactor(1, 1);
    m_splitter->setChildrenCollapsible(false);
    m_playlistList->setMinimumWidth(kPlaylistListMinimumWidth);
    m_itemTable->setMinimumWidth(kPlaylistItemTableMinimumWidth);
    m_splitter->setSizes({kPlaylistListDefaultWidth, kPlaylistSplitterMinimumTotal - kPlaylistListDefaultWidth});
    m_userSplitterSizes = {kPlaylistListDefaultWidth, kPlaylistSplitterMinimumTotal - kPlaylistListDefaultWidth};
    restylePanelBorders();

    // Affordance shown only while an importable file is dragged over the view, so
    // the user sees this page accepts the drop. Hidden (zero cost) otherwise.
    m_dropHint = new QLabel(this);
    m_dropHint->setAlignment(Qt::AlignCenter);
    m_dropHint->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_dropHint->setObjectName(QStringLiteral("PlaylistDropHint"));
    m_dropHint->setStyleSheet(QStringLiteral(
        "#PlaylistDropHint { background: rgba(0,0,0,90); color: palette(bright-text);"
        " border: 2px dashed palette(highlight); border-radius: 8px;"
        " font-size: 15px; font-weight: 600; }"));
    m_dropHint->hide();

    connect(m_playlistList, &QListWidget::currentRowChanged, this, [this](int) {
        rememberTracklistViewState();
        m_currentPlaylistId = currentPlaylistId();
        m_currentQueueSnapshotId = currentQueueSnapshotId();
        reloadItems();
    });
    connect(m_itemTable->horizontalHeader(), &QHeaderView::sectionClicked,
            this, &PlaylistView::sortByColumn);
    m_columnLayout = new ResponsiveColumnLayout(m_itemTable, playlistResponsiveSpecs(), this);
    m_columnLayout->resetToDefaults();
    m_columnLayout->setUserVisibleColumns(defaultPlaylistVisibleColumns());
    auto *columnResizer = NeighborColumnResizer::install(
        m_itemTable->horizontalHeader(), [](int column) { return minWidthForPlaylistItemColumn(column); });
    connect(columnResizer, qOverload<int, int>(&NeighborColumnResizer::columnResized), this, [this](int leftLogical, int rightLogical) {
        m_columnLayout->updateBaselineWidthsForResize(leftLogical, rightLogical);
    });
    connect(m_columnLayout, &ResponsiveColumnLayout::layoutSettingsChanged, this, [this]() {
        emit viewSettingsChanged();
    });
    connect(m_itemTable->horizontalHeader(), &QHeaderView::customContextMenuRequested,
            this, &PlaylistView::showHeaderMenu);
    connect(m_itemTable->horizontalHeader(), &QHeaderView::sectionMoved, this, [this]() {
        emit viewSettingsChanged();
    });
    connect(m_splitter, &QSplitter::splitterMoved, this, [this]() {
        // Only a real user drag updates the persisted sizes. Programmatic
        // setSizes() (defaults, resetViewSettings, redistributions on resize)
        // emits no splitterMoved, so it can never clobber a user-tuned layout.
        const QList<int> live = m_splitter->sizes();
        if (SplitterPersistence::splitterSizesAreStable(live,
                                   {kPlaylistListMinimumWidth, kPlaylistItemTableMinimumWidth},
                                   kPlaylistSplitterMinimumTotal)) {
            m_userSplitterSizes = live;
        }
        // The sidebar width changed, so the selected name may (stop) overflowing.
        updateHeader();
        emit viewSettingsChanged();
    });
    connect(m_ratingDelegate, &StarRatingDelegate::ratingEdited, this, [this](const QModelIndex &index, int rating) {
        const PlaylistItem *item = itemForDisplayRow(index.row());
        if (item != nullptr && !item->trackPath.isEmpty()) {
            if (!item->occurrenceId.isEmpty()) {
                if (const auto track = m_trackCache.constFind(item->occurrenceId); track != m_trackCache.cend())
                    emit coreRatingRequested(*track, rating);
                return;
            }
            m_itemModel->setData(m_itemModel->index(index.row(), RatingColumn), rating, Qt::EditRole);
            emit trackRatingChanged(item->trackPath, rating);
        }
    });
    connect(m_playlistList, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem *) {
        playCurrentPlaylist();
    });
    connect(m_itemTable, &QTableView::doubleClicked, this, [this](const QModelIndex &) {
        playCurrentItem();
    });
    connect(m_playlistList, &QWidget::customContextMenuRequested, this, &PlaylistView::showPlaylistMenu);
    connect(m_itemTable, &QWidget::customContextMenuRequested, this, &PlaylistView::showItemMenu);

    updatePaneFocus();
    updateHeader();
}

QVector<Search::MatchDocument> PlaylistView::searchDocuments() const
{
    const QVector<PlaylistItem> rows = displayItems();
    QVector<Search::MatchDocument> docs;
    docs.reserve(rows.size());
    for (int row = 0; row < rows.size(); ++row) {
        const PlaylistItem &item = rows.at(row);
        docs.push_back({row,
                        {
                            Search::makeField(Search::MatchFieldRole::Title, item.titleSnapshot, 400),
                            Search::makeField(Search::MatchFieldRole::Artist, item.artistSnapshot, 300),
                            Search::makeField(Search::MatchFieldRole::Album, item.albumSnapshot, 200),
                            Search::makeField(Search::MatchFieldRole::Path, item.trackPath, 60),
                            Search::makeField(Search::MatchFieldRole::Free, item.sourceText, 80),
                        },
                        {}});
    }
    return docs;
}

void PlaylistView::setLibraryServices(LibraryReader *reader, LibraryWriter *writer)
{
    m_reader = reader;
    m_writer = writer;
    if (!m_selectorContext) m_selectorContext = new QObject(this);
    reloadPlaylists();
}

bool PlaylistView::usesCorePlaylists() const
{
    return m_reader && m_reader->readsLocalCatalogue();
}

bool PlaylistView::hasFreshCoreItems(qint64 playlistId) const
{
    return usesCorePlaylists() && playlistId > 0 && !m_coreItemsStale && m_playlistItems.contains(playlistId);
}

void PlaylistView::setLoadError(const Async::Error &error, bool refreshFailed, FailedScope scope)
{
    m_failedScope = scope;
    const QString summary = Async::formatErrorSummary(error);
    m_loadError = summary;
    if (m_failureBanner != nullptr) {
        m_failureBanner->showError(error, refreshFailed);
    }
    if (!m_selectorLoading) {
        m_header->setToolTip(summary);
    }
    updateHeader();
}

void PlaylistView::clearLoadError()
{
    m_failedScope = FailedScope::None;
    if (m_failureBanner != nullptr) {
        m_failureBanner->clearError();
    }
    if (m_loadError.isEmpty() && (m_selectorLoading || m_header->toolTip().isEmpty())) {
        return;
    }
    m_loadError.clear();
    if (!m_selectorLoading) {
        m_header->setToolTip({});
    }
    updateHeader();
}

bool PlaylistView::hasLoadError() const
{
    return m_failureBanner != nullptr && m_failureBanner->hasError();
}

QString PlaylistView::corePlaylistId(qint64 row) const
{
    return m_playlists.value(row).coreId;
}

QString PlaylistView::playlistName(qint64 row) const
{
    return m_playlists.value(row).name;
}

void PlaylistView::selectCoreOccurrence(const QString &playlist, const QString &occurrence)
{
    m_afterSelectorReload = [this, playlist, occurrence] {
        const auto found = std::ranges::find(m_playlistOrder, playlist, &Playlist::coreId);
        if (found == m_playlistOrder.end()) return;
        const auto selectOccurrence = [this, occurrence] {
            for (int row = 0; row < m_itemModel->rowCount(); ++row) {
                const auto *item = itemForDisplayRow(row);
                if (!item || item->occurrenceId != occurrence) continue;
                selectItemById(item->id);
                break;
            }
        };
        if (occurrence.isEmpty()) {
            m_afterItemsPlaylistId = 0;
            m_afterItemsReload = {};
        } else if (usesCorePlaylists()) {
            m_afterItemsPlaylistId = found->id;
            m_afterItemsReload = selectOccurrence;
        }
        selectPlaylist(found->id);
        if (!occurrence.isEmpty() && !usesCorePlaylists()) {
            selectOccurrence();
        }
    };
    reloadPlaylists();
}

void PlaylistView::setPlayIntentRevision(std::shared_ptr<quint64> revision)
{
    m_playIntentRevision = revision ? std::move(revision) : std::make_shared<quint64>(0);
}

void PlaylistView::supersedePendingPlay()
{
    if (m_reader != nullptr && m_playLoadContext != nullptr) {
        m_reader->supersede(m_playLoadContext, *m_playIntentRevision);
    }
}

quint64 PlaylistView::beginPlayIntent()
{
    const quint64 revision = ++(*m_playIntentRevision);
    supersedePendingPlay();
    return revision;
}

void PlaylistView::loadCorePlaylistTracks(const QVector<qint64> &playlistIds,
                                          std::function<void(QVector<Track>)> done,
                                          std::optional<quint64> playIntentRevision)
{
    if (!usesCorePlaylists() || !m_reader || playlistIds.isEmpty() || !done) {
        return;
    }
    if (playIntentRevision && *playIntentRevision != *m_playIntentRevision) {
        return;
    }
    struct Target {
        qint64 id = 0;
        QString coreId;
    };
    QVector<Target> targets;
    targets.reserve(playlistIds.size());
    for (qint64 id : playlistIds) {
        const QString coreId = corePlaylistId(id);
        if (id > 0 && !coreId.isEmpty()) {
            targets.push_back({id, coreId});
        }
    }
    if (targets.isEmpty()) {
        return;
    }
    if (targets.size() == 1 && hasFreshCoreItems(targets.front().id)) {
        if (!playIntentRevision || *playIntentRevision == *m_playIntentRevision) {
            done(coreTracks(m_playlistItems.value(targets.front().id)));
        }
        return;
    }

    struct Batch {
        QVector<Target> targets;
        QVector<Track> tracks;
        std::function<void(QVector<Track>)> done;
        qsizetype index = 0;
        QObject *context = nullptr;
        bool ownsContext = false;
        std::optional<quint64> playIntentRevision;
    };
    auto batch = std::make_shared<Batch>();
    batch->targets = std::move(targets);
    batch->done = std::move(done);
    batch->playIntentRevision = playIntentRevision;
    if (playIntentRevision.has_value()) {
        if (m_playLoadContext == nullptr) {
            m_playLoadContext = new QObject(this);
        }
        batch->context = m_playLoadContext;
        batch->ownsContext = false;
    } else {
        batch->context = new QObject(this);
        batch->ownsContext = true;
    }

    const auto cleanup = [](const std::shared_ptr<Batch> &state) {
        if (state->ownsContext && state->context != nullptr) {
            state->context->deleteLater();
            state->context = nullptr;
        }
    };

    auto advance = [this, cleanup](const auto &self, const std::shared_ptr<Batch> &state) -> void {
        if (state->playIntentRevision && *state->playIntentRevision != *m_playIntentRevision) {
            cleanup(state);
            return;
        }
        while (state->index < state->targets.size()) {
            const Target target = state->targets.at(state->index);
            if (hasFreshCoreItems(target.id)) {
                state->tracks += coreTracks(m_playlistItems.value(target.id));
                ++state->index;
                continue;
            }
            const quint64 revision = state->playIntentRevision
                ? *state->playIntentRevision
                : static_cast<quint64>(state->index + 1);
            m_reader->corePlaylists(state->context, revision, target.coreId, /*includeItems=*/true,
                [this, self, cleanup, state, target](Async::Result<LibraryReader::PlaylistSnapshot> result) {
                    if (state->playIntentRevision && *state->playIntentRevision != *m_playIntentRevision) {
                        cleanup(state);
                        return;
                    }
                    if (!result.ok()) {
                        if (result.status == Async::Status::Failed) {
                            const QString message = result.error.message.isEmpty()
                                ? QStringLiteral("Failed to load playlist tracks")
                                : result.error.message;
                            emit playlistNotice(message);
                        }
                        cleanup(state);
                        return;
                    }
                    const qint64 resolvedId = !result.value->playlists.isEmpty()
                        ? result.value->playlists.front().id
                        : target.id;
                    for (const PlaylistItem &item : result.value->items.value(resolvedId)) {
                        if (const auto track = result.value->tracks.constFind(item.occurrenceId);
                            track != result.value->tracks.cend()) {
                            state->tracks.push_back(*track);
                        }
                    }
                    ++state->index;
                    self(self, state);
                });
            return;
        }
        if (state->playIntentRevision && *state->playIntentRevision != *m_playIntentRevision) {
            cleanup(state);
            return;
        }
        auto finish = std::move(state->done);
        cleanup(state);
        if (finish) {
            finish(std::move(state->tracks));
        }
    };
    advance(advance, batch);
}

QVector<Track> PlaylistView::coreTracks(const QVector<PlaylistItem> &items) const
{
    QVector<Track> tracks;
    for (const auto &item : items)
        if (const auto track = m_trackCache.constFind(item.occurrenceId); track != m_trackCache.cend())
            tracks.push_back(*track);
    return tracks;
}

QVector<Track> PlaylistView::selectedCoreTracks(bool play, int *start) const
{
    QVector<Track> tracks;
    const auto selected = m_itemTable->selectionModel()->selectedRows(0);
    const int current = currentItemRow();
    const bool playThrough = play && selected.size() <= 1;
    if (start) *start = 0;
    for (int row = 0; row < m_itemModel->rowCount(); ++row) {
        if (!playThrough && !selected.contains(m_itemModel->index(row, 0))
            && !(selected.isEmpty() && row == current)) continue;
        const auto *item = itemForDisplayRow(row);
        if (!item) continue;
        const auto track = m_trackCache.constFind(item->occurrenceId);
        if (track == m_trackCache.cend()) continue;
        if (start && playThrough && row == current) *start = static_cast<int>(tracks.size());
        tracks.push_back(*track);
    }
    return tracks;
}

std::vector<std::string> PlaylistView::coreOrder(const QVector<qint64> &ids) const
{
    QHash<qint64, QString> occurrences;
    for (const auto &item : m_items) occurrences.insert(item.id, item.occurrenceId);
    std::vector<std::string> order;
    order.reserve(ids.size());
    for (const auto &id : ids) order.push_back(occurrences.value(id).toStdString());
    return order;
}

void PlaylistView::setTrackFlagResolver(std::function<std::optional<bool>(const QString &, const QString &)> resolver)
{
    m_trackFlagResolver = std::move(resolver);
}

void PlaylistView::setSavedQueueEntries(const QVector<SavedQueuePlaylistEntry> &entries)
{
    m_savedQueueEntries = entries;
    reloadPlaylists();
}

qint64 PlaylistView::currentPlaylistId() const
{
    const QListWidgetItem *item = m_playlistList->currentItem();
    return item != nullptr ? item->data(PlaylistIdRole).toLongLong() : 0;
}

QString PlaylistView::currentQueueSnapshotId() const
{
    const QListWidgetItem *item = m_playlistList->currentItem();
    return item != nullptr ? item->data(QueueSnapshotIdRole).toString() : QString();
}

void PlaylistView::focusPlaylistList()
{
    m_playlistList->setFocus(Qt::OtherFocusReason);
    updatePaneFocus();
}

QString PlaylistView::viewSettingsJson() const
{
    QJsonArray visibleColumns;
    const QSet<QString> userVisible = m_columnLayout->userVisibleColumns();
    for (const PlaylistColumnSpec &spec : playlistColumns) {
        const QString key = QString::fromLatin1(spec.key);
        if (userVisible.contains(key)) {
            visibleColumns.append(key);
        }
    }

    QJsonArray unfoldedGroups;
    QStringList unfoldedKeys(m_unfoldedQueueGroups.cbegin(), m_unfoldedQueueGroups.cend());
    unfoldedKeys.sort();
    for (const QString &key : unfoldedKeys) {
        unfoldedGroups.append(key);
    }

    QJsonObject root;
    root.insert(QStringLiteral("visibleColumns"), visibleColumns);
    root.insert(QStringLiteral("unfoldedQueueGroups"), unfoldedGroups);
    root.insert(QStringLiteral("sortKey"), sortKeyToString(m_sortKey));
    root.insert(QStringLiteral("sortDescending"), m_sortDescending);
    root.insert(QStringLiteral("selectorMetadata"), selectorMetadataToString(m_selectorMetadata));
    root.insert(QStringLiteral("selectorDateFormat"), m_selectorDateFormat);
    root.insert(QStringLiteral("playlistRowHeight"), m_playlistRowHeight);
    root.insert(QStringLiteral("rowHeight"), m_itemTable->verticalHeader()->defaultSectionSize());
    root.insert(QStringLiteral("headerHeight"), m_itemTable->horizontalHeader()->height());
    root.insert(QStringLiteral("headerState"), QString::fromLatin1(m_itemTable->horizontalHeader()->saveState().toBase64()));
    // Persist the user-tuned sizes, not the live splitter sizes: programmatic
    // setSizes() must never leak into settings (see splitterMoved handler).
    root.insert(QStringLiteral("splitter"), SplitterPersistence::splitterSizesToJson(m_userSplitterSizes));
    m_columnLayout->writeSavedWidthsJson(&root);
    m_columnLayout->writePrioritiesJson(&root);
    m_columnLayout->writeMinimumWidthsJson(&root);
    m_columnLayout->writeDropOrderJson(&root);
    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact));
}

void PlaylistView::applyViewSettingsJson(const QString &json)
{
    if (json.isEmpty()) {
        return;
    }

    const QJsonObject root = QJsonDocument::fromJson(json.toUtf8()).object();
    const QJsonArray visible = root.value(QStringLiteral("visibleColumns")).toArray();
    QSet<QString> visibleKeys = m_columnLayout->userVisibleColumns();
    if (!visible.isEmpty()) {
        visibleKeys.clear();
        for (const QJsonValue &value : visible) {
            const QString key = value.toString();
            if (!key.isEmpty()) {
                visibleKeys.insert(key);
            }
        }
    }

    m_unfoldedQueueGroups.clear();
    for (const QJsonValue &value : root.value(QStringLiteral("unfoldedQueueGroups")).toArray()) {
        const QString key = value.toString();
        if (!key.isEmpty()) {
            m_unfoldedQueueGroups.insert(key);
        }
    }
    m_sortKey = sortKeyFromString(root.value(QStringLiteral("sortKey")).toString());
    m_sortDescending = root.value(QStringLiteral("sortDescending")).toBool(false);
    if (root.contains(QStringLiteral("selectorMetadata"))) {
        m_selectorMetadata = selectorMetadataFromString(root.value(QStringLiteral("selectorMetadata")).toString());
    } else if (root.contains(QStringLiteral("showCreatedDate"))) {
        m_selectorMetadata = root.value(QStringLiteral("showCreatedDate")).toBool(true)
            ? SelectorMetadata::CreatedAt
            : SelectorMetadata::None;
    } else {
        m_selectorMetadata = SelectorMetadata::UpdatedAt;
    }
    m_selectorDateFormat = root.value(QStringLiteral("selectorDateFormat")).toString(defaultTimestampFormat()).trimmed();
    if (m_selectorDateFormat.isEmpty()) {
        m_selectorDateFormat = defaultTimestampFormat();
    }
    m_playlistRowHeight = std::clamp(root.value(QStringLiteral("playlistRowHeight")).toInt(18), 18, 48);
    m_itemTable->verticalHeader()->setDefaultSectionSize(std::clamp(root.value(QStringLiteral("rowHeight")).toInt(20), 18, 48));
    setHeaderHeight(root.value(QStringLiteral("headerHeight")).toInt(20));
    const QByteArray headerState = QByteArray::fromBase64(root.value(QStringLiteral("headerState")).toString().toLatin1());
    if (!headerState.isEmpty()) {
        m_itemTable->horizontalHeader()->restoreState(headerState);
    }
    // Restore splitter sizes only if they pass the stability check, so a
    // degenerate distribution (legacy setting, hand-edit, or a snapshot taken
    // in a tiny window) can never shrink the playlist list to a sliver or
    // stretch it across the whole view. Stable sizes also become the new
    // user-tuned baseline; unstable ones leave the constructor defaults in
    // place.
    if (SplitterPersistence::restoreSplitterIfStable(m_splitter,
            root.value(QStringLiteral("splitter")).toArray(),
            {kPlaylistListMinimumWidth, kPlaylistItemTableMinimumWidth},
            kPlaylistSplitterMinimumTotal)) {
        m_userSplitterSizes = m_splitter->sizes();
    }
    m_itemTable->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    m_columnLayout->applyPrioritiesJson(root);
    m_columnLayout->applyMinimumWidthsJson(root);
    m_columnLayout->applyDropOrderJson(root);
    m_columnLayout->applySavedWidthsJson(root);
    m_columnLayout->setUserVisibleColumns(visibleKeys);
}

void PlaylistView::resetViewSettings()
{
    const QSignalBlocker headerBlocker(m_itemTable->horizontalHeader());
    for (const PlaylistColumnSpec &spec : playlistColumns) {
        m_itemTable->horizontalHeader()->setSectionResizeMode(spec.index, QHeaderView::Interactive);
    }
    for (int visual = 0; visual < PlaylistItemColumnCount; ++visual) {
        m_itemTable->horizontalHeader()->moveSection(m_itemTable->horizontalHeader()->visualIndex(visual), visual);
    }
    m_sortKey = SortKey::Ordinal;
    m_sortDescending = false;
    m_unfoldedQueueGroups.clear();  // groups fold by default
    m_selectorMetadata = SelectorMetadata::UpdatedAt;
    m_selectorDateFormat = defaultTimestampFormat();
    m_playlistRowHeight = 18;
    setHeaderHeight(20);
    m_itemTable->verticalHeader()->setDefaultSectionSize(20);
    m_splitter->setSizes({kPlaylistListDefaultWidth, kPlaylistSplitterMinimumTotal - kPlaylistListDefaultWidth});
    m_userSplitterSizes = {kPlaylistListDefaultWidth, kPlaylistSplitterMinimumTotal - kPlaylistListDefaultWidth};
    m_columnLayout->resetToDefaults();
    m_columnLayout->setUserVisibleColumns(defaultPlaylistVisibleColumns());
    populateItems();
    reloadPlaylists();
    emit viewSettingsChanged();
}

void PlaylistView::configureMetadataDisplay(QWidget *parent)
{
    QDialog dialog(parent == nullptr ? this : parent);
    dialog.setWindowTitle(QStringLiteral("Playlist metadata display"));
    auto *layout = new QFormLayout(&dialog);

    auto *metadata = new QComboBox(&dialog);
    const QStringList labels = {
        QStringLiteral("Modified timestamp"),
        QStringLiteral("Created timestamp"),
        QStringLiteral("Comment"),
        QStringLiteral("None"),
    };
    const QVector<SelectorMetadata> values = {
        SelectorMetadata::UpdatedAt,
        SelectorMetadata::CreatedAt,
        SelectorMetadata::Comment,
        SelectorMetadata::None,
    };
    for (const QString &label : labels) {
        metadata->addItem(label);
    }
    metadata->setCurrentIndex(static_cast<int>(std::max<qsizetype>(0, values.indexOf(m_selectorMetadata))));
    layout->addRow(QStringLiteral("Metadata line:"), metadata);

    auto *dateFormat = new QLineEdit(m_selectorDateFormat, &dialog);
    dateFormat->setPlaceholderText(defaultTimestampFormat());
    layout->addRow(QStringLiteral("Date format:"), dateFormat);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    layout->addRow(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    const int index = metadata->currentIndex();
    if (index < 0 || index >= values.size()) {
        return;
    }
    m_selectorMetadata = values.at(index);
    m_selectorDateFormat = dateFormat->text().trimmed();
    if (m_selectorDateFormat.isEmpty()) {
        m_selectorDateFormat = defaultTimestampFormat();
    }
    reloadPlaylists();
    emit viewSettingsChanged();
}

void PlaylistView::setHeaderHeight(int height)
{
    m_itemTable->horizontalHeader()->setFixedHeight(std::clamp(height, 18, 40));
}

void PlaylistView::populatePlaylists()
{
    if (m_reader == nullptr) {
        return;
    }
    rememberTracklistViewState();
    const QSignalBlocker blockSelection(m_playlistList);
    const qint64 keep = m_currentPlaylistId;
    const QString keepQueueId = m_currentQueueSnapshotId;
    m_playlistList->clear();
    const bool listActive = m_playlistList->hasFocus() || !m_itemTable->hasFocus();
    const QVector<Playlist> playlists = m_playlistOrder;
    for (const Playlist &playlist : playlists) {
        QString text = playlist.name;
        auto *item = new QListWidgetItem(text, m_playlistList);
        item->setData(PlaylistIdRole, playlist.id);
        item->setData(QueueSnapshotIdRole, QString());
        item->setData(PlaylistKindRole, QStringLiteral("playlist"));
        item->setData(PlaylistNameRole, playlist.name);
        item->setData(PlaylistItemCountRole, playlist.itemCount);
        item->setData(PlaylistImportingRole, m_importingPlaylists.contains(playlist.id));
        item->setData(PlaylistCreatedAtRole, playlist.createdAt);
        item->setData(PlaylistUpdatedAtRole, playlist.updatedAt);
        item->setData(PlaylistShowCreatedRole, !selectorMetadataForPlaylist(playlist).isEmpty());
        item->setData(PlaylistMetaRole, selectorMetadataForPlaylist(playlist));
        item->setData(PlaylistListActiveRole, listActive);
        if (!playlist.comment.isEmpty()) {
            item->setToolTip(playlist.comment);
        }
    }
    if (!m_savedQueueEntries.isEmpty()) {
        auto *spacer = new QListWidgetItem(QString(), m_playlistList);
        spacer->setFlags(Qt::NoItemFlags);
        spacer->setData(PlaylistKindRole, QStringLiteral("spacer"));
        spacer->setData(PlaylistSpacerRole, true);

        // Three foldable groups in fixed order: the user's own saves first,
        // then the automatic backlog, then saved radio sessions.
        struct QueueGroup {
            SavedQueuePlaylistEntry::Kind kind;
            QString title;
        };
        const QueueGroup groups[] = {
            {SavedQueuePlaylistEntry::Kind::Manual, QStringLiteral("Saved queues")},
            {SavedQueuePlaylistEntry::Kind::Auto, QStringLiteral("Auto-saved")},
            {SavedQueuePlaylistEntry::Kind::Radio, QStringLiteral("Radio sessions")},
        };
        for (const QueueGroup &group : groups) {
            QVector<const SavedQueuePlaylistEntry *> entries;
            for (const SavedQueuePlaylistEntry &queue : m_savedQueueEntries) {
                if (queue.kind == group.kind) {
                    entries.push_back(&queue);
                }
            }
            if (entries.isEmpty()) {
                continue;
            }
            const QString groupKey = queueGroupKey(group.kind);
            const bool folded = !m_unfoldedQueueGroups.contains(groupKey);

            auto *separator = new QListWidgetItem(group.title, m_playlistList);
            separator->setFlags(Qt::NoItemFlags);
            separator->setData(PlaylistIdRole, 0);
            separator->setData(QueueSnapshotIdRole, QString());
            separator->setData(PlaylistKindRole, QStringLiteral("separator"));
            separator->setData(PlaylistNameRole,
                               queueGroupHeaderText(group.title, static_cast<int>(entries.size()), folded));
            separator->setData(PlaylistItemCountRole, 0);
            separator->setData(PlaylistCreatedAtRole, 0);
            separator->setData(PlaylistUpdatedAtRole, 0);
            separator->setData(PlaylistShowCreatedRole, false);
            separator->setData(PlaylistMetaRole, QString());
            separator->setData(PlaylistListActiveRole, listActive);
            separator->setData(PlaylistSeparatorRole, true);
            separator->setData(PlaylistGroupRole, groupKey);

            for (const SavedQueuePlaylistEntry *queue : entries) {
                auto *item = new QListWidgetItem(queue->name, m_playlistList);
                item->setData(PlaylistIdRole, 0);
                item->setData(QueueSnapshotIdRole, queue->snapshotKey.isEmpty() ? queue->id : queue->snapshotKey);
                item->setData(PlaylistKindRole, QStringLiteral("queue"));
                item->setData(PlaylistNameRole, queue->name);
                item->setData(PlaylistItemCountRole, queue->items.size());
                item->setData(PlaylistCreatedAtRole, queue->savedAt);
                item->setData(PlaylistUpdatedAtRole, queue->savedAt);
                item->setData(PlaylistShowCreatedRole, !selectorMetadataForSavedQueue(*queue).isEmpty());
                item->setData(PlaylistMetaRole, selectorMetadataForSavedQueue(*queue));
                item->setData(PlaylistListActiveRole, listActive);
                item->setData(PlaylistSeparatorRole, false);
                item->setData(PlaylistGroupRole, groupKey);
                item->setHidden(folded);
            }
        }
    }
    applyPlaylistRowHeights();
    if (!keepQueueId.isEmpty()) {
        for (int row = 0; row < m_playlistList->count(); ++row) {
            QListWidgetItem *item = m_playlistList->item(row);
            if (item->data(QueueSnapshotIdRole).toString() == keepQueueId) {
                // Re-selecting a queue inside a folded group unfolds the group
                // first so the selection isn't restored onto a hidden row.
                if (item->isHidden()) {
                    setQueueGroupFolded(item->data(PlaylistGroupRole).toString(), false);
                }
                m_playlistList->setCurrentRow(row);
                m_currentPlaylistId = currentPlaylistId();
                m_currentQueueSnapshotId = currentQueueSnapshotId();
                showCachedItems();
                updatePaneFocus();
                updateHeader();
                return;
            }
        }
    }
    if (keep > 0) selectPlaylist(keep);
    if (m_playlistList->currentRow() < 0 && m_playlistList->count() > 0)
        m_playlistList->setCurrentRow(nextSelectablePlaylistRow(m_playlistList, 0, +1));
    m_currentPlaylistId = currentPlaylistId();
    m_currentQueueSnapshotId = currentQueueSnapshotId();
    if (usesCorePlaylists()
        && (m_currentPlaylistId <= 0 || !m_currentQueueSnapshotId.isEmpty()
            || !m_playlistItems.contains(m_currentPlaylistId))) {
        m_playlistItems.clear();
        m_trackCache.clear();
    }
    showCachedItems();
    updatePaneFocus();
    updateHeader();
}

void PlaylistView::selectPlaylist(qint64 playlistId)
{
    for (int row = 0; row < m_playlistList->count(); ++row) {
        if (m_playlistList->item(row)->data(PlaylistIdRole).toLongLong() == playlistId) {
            m_playlistList->setCurrentRow(row);
            return;
        }
    }
}

void PlaylistView::selectForDemo(const QString &name, const QString &trackQuery)
{
    m_afterSelectorReload = [this, name, trackQuery] {
        int selected = -1;
        for (int row = 0; row < m_playlistList->count(); ++row) {
            const auto *item = m_playlistList->item(row);
            if (item->isHidden() || !(item->flags() & Qt::ItemIsSelectable)) continue;
            if (selected < 0) selected = row;
            if (!name.isEmpty() && item->data(PlaylistNameRole).toString().compare(name, Qt::CaseInsensitive) == 0) {
                selected = row;
                break;
            }
        }
        if (selected < 0) return;
        const auto focusMatch = [this, trackQuery] {
            const int trackRow = std::max(0, Search::firstPanelMatchRow(searchDocuments(), trackQuery));
            if (m_itemModel->rowCount() > 0) {
                setCurrentItemRow(trackRow);
                m_itemTable->setFocus(Qt::OtherFocusReason);
            }
        };
        const qint64 targetId = m_playlistList->item(selected)->data(PlaylistIdRole).toLongLong();
        const bool targetIsCorePlaylist = usesCorePlaylists() && targetId > 0;
        if (targetIsCorePlaylist) {
            m_afterItemsPlaylistId = targetId;
            m_afterItemsReload = focusMatch;
        } else {
            m_afterItemsPlaylistId = 0;
            m_afterItemsReload = {};
        }
        m_playlistList->setCurrentRow(selected);
        m_playlistList->scrollToItem(m_playlistList->item(selected));
        if (!targetIsCorePlaylist) {
            showCachedItems();
            focusMatch();
        }
    };
    reloadPlaylists();
}

void PlaylistView::selectItemById(qint64 itemId)
{
    if (itemId <= 0) {
        return;
    }
    for (int row = 0; row < m_itemModel->rowCount(); ++row) {
        if (const PlaylistItem *item = itemForDisplayRow(row); item != nullptr && item->id == itemId) {
            m_itemTable->setFocus(Qt::OtherFocusReason);
            setCurrentItemRow(row);
            return;
        }
    }
}

void PlaylistView::setPlaylistImporting(qint64 playlistId, bool importing)
{
    if (playlistId <= 0) {
        return;
    }
    const bool had = m_importingPlaylists.contains(playlistId);
    if (importing == had) {
        return;
    }
    if (importing) {
        m_importingPlaylists.insert(playlistId);
    } else {
        m_importingPlaylists.remove(playlistId);
    }
    // Run the spinner animation only while something is importing.
    if (m_spinnerTimer != nullptr) {
        if (!m_importingPlaylists.isEmpty() && !m_spinnerTimer->isActive()) {
            m_spinnerTimer->start();
        } else if (m_importingPlaylists.isEmpty() && m_spinnerTimer->isActive()) {
            m_spinnerTimer->stop();
        }
    }
    // Update just the affected selector row's importing flag in place.
    for (int row = 0; row < m_playlistList->count(); ++row) {
        if (m_playlistList->item(row)->data(PlaylistIdRole).toLongLong() == playlistId) {
            m_playlistList->item(row)->setData(PlaylistImportingRole, importing);
            break;
        }
    }
    m_playlistList->viewport()->update();
}

void PlaylistView::refreshImportingPlaylist(qint64 playlistId)
{
    if (m_reader == nullptr || playlistId <= 0) {
        return;
    }
    // Keep the selector count current as items stream in.
    const int count = m_playlists.value(playlistId).itemCount;
    for (int row = 0; row < m_playlistList->count(); ++row) {
        if (m_playlistList->item(row)->data(PlaylistIdRole).toLongLong() == playlistId) {
            m_playlistList->item(row)->setData(PlaylistItemCountRole, count);
            break;
        }
    }
    m_playlistList->viewport()->update();
    // If the user is watching this playlist, show the new rows live.
    if (playlistId == m_currentPlaylistId) showCachedItems();
}

void PlaylistView::showCachedItems()
{
    const QString targetKey = tracklistViewStateKey();
    if (m_loadedTracklistStateKey == targetKey) {
        rememberTracklistViewState();
    }
    m_items.clear();
    if (!m_currentQueueSnapshotId.isEmpty()) {
        for (const SavedQueuePlaylistEntry &queue : m_savedQueueEntries) {
            const QString key = queue.snapshotKey.isEmpty() ? queue.id : queue.snapshotKey;
            if (key == m_currentQueueSnapshotId || queue.id == m_currentQueueSnapshotId) {
                m_items = queue.items;
                break;
            }
        }
    } else if (m_reader != nullptr && m_currentPlaylistId > 0) {
        if (usesCorePlaylists() && !m_playlistItems.contains(m_currentPlaylistId)) {
            m_loadedTracklistStateKey.clear();
            populateItems(TableViewState::Snapshot{});
            return;
        }
        m_items = m_playlistItems.value(m_currentPlaylistId);
    }
    refreshItemRatings();
    const auto stateIt = m_tracklistViewStates.constFind(targetKey);
    const TableViewState::Snapshot state = stateIt == m_tracklistViewStates.cend()
        ? TableViewState::Snapshot{}
        : stateIt.value();
    m_loadedTracklistStateKey = targetKey;
    populateItems(state);
    emit viewSettingsChanged();
}

void PlaylistView::refreshItemRatings()
{
    if (usesCorePlaylists() || m_trackCache.isEmpty()) {
        return;
    }
    for (PlaylistItem &item : m_items) {
        if (item.trackPath.isEmpty()) {
            continue;
        }
        const Track track = m_trackCache.value(item.trackPath);
        if (!track.path.isEmpty()) {
            item.effectiveRating0To100 = track.effectiveRating0To100;
        }
    }
}

void PlaylistView::updateTrackRating(const QString &path, int effectiveRating0To100, const QString &recordingSubject,
                                     bool revertToFileTag)
{
    if (path.isEmpty() && recordingSubject.isEmpty()) {
        return;
    }
    const auto resolvedRating = [&](const PlaylistItem &item) {
        return revertToFileTag ? item.fileRating0To100 : effectiveRating0To100;
    };
    for (PlaylistItem &item : m_items) {
        if (playlistItemMatchesRating(item, path, recordingSubject)) {
            item.effectiveRating0To100 = resolvedRating(item);
            if (usesCorePlaylists()) {
                if (const auto it = m_trackCache.find(item.occurrenceId); it != m_trackCache.end()) {
                    it->effectiveRating0To100 = revertToFileTag ? it->rating0To100 : effectiveRating0To100;
                    it->hasUserRating = !revertToFileTag && effectiveRating0To100 >= 0;
                }
            }
        }
    }
    for (QVector<PlaylistItem> &items : m_playlistItems) {
        for (PlaylistItem &item : items) {
            if (playlistItemMatchesRating(item, path, recordingSubject)) {
                item.effectiveRating0To100 = resolvedRating(item);
                if (usesCorePlaylists()) {
                    if (const auto it = m_trackCache.find(item.occurrenceId); it != m_trackCache.end()) {
                        it->effectiveRating0To100 = revertToFileTag ? it->rating0To100 : effectiveRating0To100;
                        it->hasUserRating = !revertToFileTag && effectiveRating0To100 >= 0;
                    }
                }
            }
        }
    }
    for (SavedQueuePlaylistEntry &queue : m_savedQueueEntries) {
        for (PlaylistItem &item : queue.items) {
            if (playlistItemMatchesRating(item, path, recordingSubject)) {
                item.effectiveRating0To100 = resolvedRating(item);
            }
        }
    }
    if (!usesCorePlaylists() && !path.isEmpty()) {
        // A streaming import refreshes every item's rating from this cache, so it
        // must hold the edit too or the next refresh reverts the shown stars.
        if (const auto it = m_trackCache.find(path); it != m_trackCache.end()) {
            it->effectiveRating0To100 = revertToFileTag ? it->rating0To100 : effectiveRating0To100;
        }
    }
    if (m_itemModel != nullptr) {
        m_itemModel->updateRatingForTrack(path, effectiveRating0To100, recordingSubject, revertToFileTag);
    }
}

QVector<PlaylistItem> PlaylistView::displayItems() const
{
    QVector<PlaylistItem> sorted = m_items;
    if (m_sortKey == SortKey::Ordinal) {
        // Canonical order; m_items already arrives ordered by ordinal.
        if (m_sortDescending) {
            std::reverse(sorted.begin(), sorted.end());
        }
        return sorted;
    }
    const auto cmp = [this](const PlaylistItem &a, const PlaylistItem &b) {
        int c = 0;
        switch (m_sortKey) {
        case SortKey::AddedAt:
            c = a.addedAt < b.addedAt ? -1 : (a.addedAt > b.addedAt ? 1 : 0);
            break;
        case SortKey::Title:
            c = a.titleSnapshot.localeAwareCompare(b.titleSnapshot);
            break;
        case SortKey::Artist:
            c = a.artistSnapshot.localeAwareCompare(b.artistSnapshot);
            break;
        case SortKey::Album:
            c = a.albumSnapshot.localeAwareCompare(b.albumSnapshot);
            break;
        case SortKey::Duration:
            c = a.durationMs < b.durationMs ? -1 : (a.durationMs > b.durationMs ? 1 : 0);
            break;
        case SortKey::Rating:
            c = a.effectiveRating0To100 < b.effectiveRating0To100 ? -1 : (a.effectiveRating0To100 > b.effectiveRating0To100 ? 1 : 0);
            break;
        case SortKey::Ordinal:
            break;
        }
        if (c == 0) {
            c = a.ordinal - b.ordinal;  // stable tiebreak on canonical position
        }
        return m_sortDescending ? c > 0 : c < 0;
    };
    std::stable_sort(sorted.begin(), sorted.end(), cmp);
    return sorted;
}

void PlaylistView::populateItems()
{
    populateItems(TableViewState::capture(*m_itemTable));
}

void PlaylistView::populateItems(const TableViewState::Snapshot &state)
{
    const QVector<PlaylistItem> rows = displayItems();
    m_itemModel->setItems(rows);
    TableViewState::restore(*m_itemTable, state);
    updateHeader();
    updatePlayingHighlight();
    QStringList paths;
    paths.reserve(m_items.size());
    for (const PlaylistItem &item : m_items) if (!item.trackPath.isEmpty()) paths.push_back(item.trackPath);
    if (paths != m_annotationPaths) {
        m_annotationPaths = paths;
        emit itemPathsLoaded(paths);
    }
}

void PlaylistView::cycleAddedSort()
{
    // Toggle Newest -> Oldest -> back to canonical ordinal.
    if (m_sortKey != SortKey::AddedAt) {
        m_sortKey = SortKey::AddedAt;
        m_sortDescending = true;  // Newest first
    } else if (m_sortDescending) {
        m_sortDescending = false; // Oldest first
    } else {
        m_sortKey = SortKey::Ordinal;
        m_sortDescending = false;
    }
    populateItems();
}

void PlaylistView::sortByColumn(int column)
{
    const SortKey key = [column]() {
        switch (column) {
        case 1: return SortKey::Title;
        case 2: return SortKey::Artist;
        case 3: return SortKey::Album;
        case 4: return SortKey::Duration;
        case 5: return SortKey::Rating;
        default: return SortKey::Ordinal;  // "#" column restores canonical order
        }
    }();
    if (key == m_sortKey && key != SortKey::Ordinal) {
        m_sortDescending = !m_sortDescending;  // re-click flips direction
    } else {
        m_sortKey = key;
        m_sortDescending = false;
    }
    populateItems();
    emit viewSettingsChanged();
}

// The heading duplicates the sidebar's selected row, so it stays hidden unless
// the selected name is elided there — then the header is the one place the
// full name can still be read. The keybinding cheat line keeps showing when
// nothing is selected at all (an empty, first-run selector).
void PlaylistView::updateHeader()
{
    if (!m_loadError.isEmpty()) {
        m_header->setText(m_loadError);
        m_header->show();
        return;
    }
    if (currentSelectionIsSavedQueue()) {
        if (!selectedNameOverflowsSidebar()) {
            m_header->hide();
            return;
        }
        const QListWidgetItem *current = m_playlistList->currentItem();
        const QString name = current != nullptr ? current->data(PlaylistNameRole).toString() : QString();
        m_header->setText(QStringLiteral("%1 (saved queue, %2 items)").arg(name).arg(m_items.size()));
        m_header->show();
        return;
    }
    if (m_currentPlaylistId <= 0) {
        m_header->setText(QStringLiteral(
            "Playlists   a: new   r: rename   C-d: delete   x: export   =/+: add song   i: import   T: toggle date   "
            "z: fold group   Enter: play   l: open   "
            "(inside) =/+: add   a: add-to-playlist   e: edit   C-d: remove   Shift+j/k: move   s: sort   u: undo   Enter: play"));
        m_header->show();
        return;
    }
    if (!selectedNameOverflowsSidebar()) {
        m_header->hide();
        return;
    }
    const QListWidgetItem *current = m_playlistList->currentItem();
    const QString name = current != nullptr ? current->data(PlaylistNameRole).toString() : QString();
    const int count = (usesCorePlaylists() && !m_playlistItems.contains(m_currentPlaylistId))
        ? m_playlists.value(m_currentPlaylistId).itemCount
        : static_cast<int>(m_items.size());
    m_header->setText(QStringLiteral("%1 (%2 items)").arg(name).arg(count));
    m_header->show();
}

bool PlaylistView::selectedNameOverflowsSidebar() const
{
    const QListWidgetItem *current = m_playlistList->currentItem();
    if (current == nullptr) {
        return false;
    }
    const QFontMetrics fm(m_playlistList->font());
    const QString name = current->data(PlaylistNameRole).toString();
    const QString count = QString::number(current->data(PlaylistItemCountRole).toInt());
    // Mirror PlaylistListDelegate::paint's name rect: 6px text margins each
    // side, the right-aligned count plus its 8px gap, and the 12px spinner
    // strip (plus 5px gap) while the playlist is importing.
    int available = m_playlistList->viewport()->width() - 12 - (fm.horizontalAdvance(count) + 8);
    if (current->data(PlaylistImportingRole).toBool()) {
        available -= 17;
    }
    return fm.horizontalAdvance(name) > available;
}

const PlaylistItem *PlaylistView::itemForDisplayRow(int row) const
{
    return m_itemModel != nullptr ? m_itemModel->itemAt(row) : nullptr;
}

bool PlaylistView::currentSelectionIsSavedQueue() const
{
    return !m_currentQueueSnapshotId.isEmpty();
}

QStringList PlaylistView::pathsForSavedQueue(const QString &snapshotId, int *startIndex) const
{
    QStringList paths;
    if (startIndex != nullptr) {
        *startIndex = 0;
    }
    const int current = currentItemRow();
    for (const SavedQueuePlaylistEntry &queue : m_savedQueueEntries) {
        const QString key = queue.snapshotKey.isEmpty() ? queue.id : queue.snapshotKey;
        if (key != snapshotId && queue.id != snapshotId) {
            continue;
        }
        for (int row = 0; row < queue.items.size(); ++row) {
            const PlaylistItem &item = queue.items.at(row);
            if (!isPlayablePlaylistItem(item)) {
                continue;
            }
            if (row == current && startIndex != nullptr) {
                *startIndex = static_cast<int>(paths.size());
            }
            paths << item.trackPath;
        }
        break;
    }
    return paths;
}

QStringList PlaylistView::selectedItemPaths(int *startIndex) const
{
    if (currentSelectionIsSavedQueue()) {
        return pathsForSavedQueue(m_currentQueueSnapshotId, startIndex);
    }
    QStringList paths;
    int first = -1;
    const QModelIndexList selected = m_itemTable->selectionModel() != nullptr
        ? m_itemTable->selectionModel()->selectedRows(0)
        : QModelIndexList();
    if (selected.size() > 1) {
        QVector<int> rows;
        for (const QModelIndex &index : selected) {
            rows.push_back(index.row());
        }
        std::sort(rows.begin(), rows.end());  // honor on-screen (display) order
        for (int row : rows) {
            const PlaylistItem *item = itemForDisplayRow(row);
            if (item != nullptr && isPlayablePlaylistItem(*item)) {
                paths << item->trackPath;
            }
        }
        if (startIndex != nullptr) {
            *startIndex = 0;
        }
        return paths;
    }
    // Single selection: hand the whole playlist (in display order) over so
    // playback continues past the chosen row, with startIndex pointing at it.
    const int current = currentItemRow();
    for (int row = 0; row < m_itemModel->rowCount(); ++row) {
        const PlaylistItem *item = itemForDisplayRow(row);
        if (item == nullptr || !isPlayablePlaylistItem(*item)) {
            continue;
        }
        if (row == current) {
            first = static_cast<int>(paths.size());
        }
        paths << item->trackPath;
    }
    if (startIndex != nullptr) {
        *startIndex = std::max(0, first);
    }
    return paths;
}

QStringList PlaylistView::selectedOnlyItemPaths() const
{
    QStringList paths;
    QVector<int> rows;
    const QModelIndexList selected = m_itemTable->selectionModel() != nullptr
        ? m_itemTable->selectionModel()->selectedRows(0)
        : QModelIndexList();
    if (selected.isEmpty()) {
        rows.push_back(currentItemRow());
    } else {
        rows.reserve(selected.size());
        for (const QModelIndex &index : selected) {
            rows.push_back(index.row());
        }
        std::sort(rows.begin(), rows.end());
    }

    for (int row : rows) {
        const PlaylistItem *item = itemForDisplayRow(row);
        if (item != nullptr && isPlayablePlaylistItem(*item)) {
            paths << item->trackPath;
        }
    }
    return paths;
}

void PlaylistView::playCurrentPlaylist()
{
    if (currentSelectionIsSavedQueue()) {
        beginPlayIntent();
        emit playSavedQueueRequested(m_currentQueueSnapshotId, 0);
        return;
    }
    if (m_reader == nullptr || m_currentPlaylistId <= 0) {
        return;
    }
    if (usesCorePlaylists()) {
        const qint64 playlistId = m_currentPlaylistId;
        const quint64 playRevision = beginPlayIntent();
        loadCorePlaylistTracks({playlistId}, [this, playlistId, playRevision](QVector<Track> tracks) {
            if (playRevision != *m_playIntentRevision) return;
            if (!tracks.isEmpty()) emit corePlayRequested(std::move(tracks), 0, playlistId);
        }, playRevision);
        return;
    }
    QStringList paths;
    for (const PlaylistItem &item : m_playlistItems.value(m_currentPlaylistId)) {
        if (isPlayablePlaylistItem(item)) {
            paths << item.trackPath;
        }
    }
    if (!paths.isEmpty()) {
        beginPlayIntent();
        emit playPathsRequested(paths, 0);
    }
}

void PlaylistView::addCurrentPlaylistToQueue()
{
    enqueueCurrentPlaylist(/*playNext=*/false, /*temporary=*/false);
}

void PlaylistView::playNextCurrentPlaylist()
{
    enqueueCurrentPlaylist(/*playNext=*/true, /*temporary=*/false);
}

void PlaylistView::enqueueCurrentPlaylist(bool playNext, bool temporary)
{
    if (currentSelectionIsSavedQueue()) {
        // Saved queues are not the playlist that backs the queue, so there is
        // nothing to mirror — "temporary" collapses to the normal saved-queue add.
        if (playNext) {
            emit playNextSavedQueueRequested(m_currentQueueSnapshotId);
        } else {
            emit addSavedQueueToQueueRequested(m_currentQueueSnapshotId);
        }
        return;
    }
    if (m_reader == nullptr || m_currentPlaylistId <= 0) {
        return;
    }
    if (usesCorePlaylists()) {
        const qint64 playlistId = m_currentPlaylistId;
        loadCorePlaylistTracks({playlistId}, [this, playNext, temporary](QVector<Track> tracks) {
            if (!tracks.isEmpty()) emit coreQueueRequested(std::move(tracks), playNext, temporary);
        });
        return;
    }
    QStringList paths;
    for (const PlaylistItem &item : m_playlistItems.value(m_currentPlaylistId)) {
        if (isPlayablePlaylistItem(item)) {
            paths << item.trackPath;
        }
    }
    if (paths.isEmpty()) {
        return;
    }
    if (playNext) {
        temporary ? emit playNextPathsTemporaryRequested(paths) : emit playNextPathsRequested(paths);
    } else {
        temporary ? emit addPathsToQueueTemporaryRequested(paths) : emit addPathsToQueueRequested(paths);
    }
}

void PlaylistView::addSongToCurrentPlaylist()
{
    if (!currentSelectionIsSavedQueue() && m_currentPlaylistId > 0) {
        emit addSongRequested(m_currentPlaylistId);
    }
}

void PlaylistView::importIntoCurrentPlaylist()
{
    if (!usesCorePlaylists() && !currentSelectionIsSavedQueue() && m_currentPlaylistId > 0) {
        emit importRequested(m_currentPlaylistId);
    }
}

void PlaylistView::addPlaylistImportAction(QMenu &menu)
{
    if (usesCorePlaylists()) {
        menu.addAction(QStringLiteral("Import portable data…"), this, &PlaylistView::importPortableData);
    } else {
        auto *action = menu.addAction(QStringLiteral("Import into this playlist…"), this, &PlaylistView::importIntoCurrentPlaylist);
        action->setEnabled(!currentSelectionIsSavedQueue() && m_currentPlaylistId > 0);
    }
}

void PlaylistView::moveCurrentItemUp()
{
    moveSelectedItems(-1);
}

void PlaylistView::moveCurrentItemDown()
{
    moveSelectedItems(+1);
}

void PlaylistView::playCurrentItem()
{
    if (currentSelectionIsSavedQueue()) {
        int startIndex = 0;
        const QStringList paths = selectedItemPaths(&startIndex);
        if (!paths.isEmpty()) {
            beginPlayIntent();
            emit playSavedQueueRequested(m_currentQueueSnapshotId, startIndex);
        }
        return;
    }
    int startIndex = 0;
    if (usesCorePlaylists()) {
        const auto tracks = selectedCoreTracks(true, &startIndex);
        if (!tracks.isEmpty()) {
            beginPlayIntent();
            emit corePlayRequested(tracks, startIndex, m_currentPlaylistId);
        }
        return;
    }
    const QStringList paths = selectedItemPaths(&startIndex);
    if (!paths.isEmpty()) {
        beginPlayIntent();
        emit playPathsRequested(paths, startIndex);
    }
}

void PlaylistView::playNextSelectedItems()
{
    enqueueSelectedItems(/*playNext=*/true, /*temporary=*/false);
}

void PlaylistView::addSelectedItemsToQueue()
{
    enqueueSelectedItems(/*playNext=*/false, /*temporary=*/false);
}

void PlaylistView::enqueueSelectedItems(bool playNext, bool temporary)
{
    if (usesCorePlaylists() && !currentSelectionIsSavedQueue()) {
        const auto tracks = selectedCoreTracks(false);
        if (!tracks.isEmpty()) emit coreQueueRequested(tracks, playNext, temporary);
        return;
    }
    const QStringList paths = selectedOnlyItemPaths();
    if (paths.isEmpty()) {
        return;
    }
    if (playNext) {
        temporary ? emit playNextPathsTemporaryRequested(paths) : emit playNextPathsRequested(paths);
    } else {
        temporary ? emit addPathsToQueueTemporaryRequested(paths) : emit addPathsToQueueRequested(paths);
    }
}

void PlaylistView::addSelectedItemsToPlaylist()
{
    if (usesCorePlaylists() && !currentSelectionIsSavedQueue()) {
        const auto tracks = selectedCoreTracks(false);
        if (!tracks.isEmpty()) emit coreAddToPlaylistRequested(tracks);
        return;
    }
    const QStringList paths = selectedOnlyItemPaths();
    if (!paths.isEmpty()) {
        emit addToPlaylistRequested(paths);
    }
}

void PlaylistView::editCurrentItem()
{
    const PlaylistItem *item = itemForDisplayRow(currentItemRow());
    if (item != nullptr && m_currentPlaylistId > 0) {
        emit editItemRequested(m_currentPlaylistId, item->id, item->query);
    }
}

void PlaylistView::showPlaylistMenu(const QPoint &pos)
{
    QListWidgetItem *clicked = m_playlistList->itemAt(pos);
    const int row = m_playlistList->row(clicked);
    // Right-clicking inside an existing multi-selection keeps it (so the bulk
    // menu can act on it); clicking elsewhere collapses to the clicked row.
    if (row >= 0 && !clicked->isSelected()) {
        m_playlistList->setCurrentRow(row);
    }

    const QList<QListWidgetItem *> selection = selectedEntryItems();
    if (selection.size() > 1) {
        int playlists = 0;
        int queues = 0;
        for (const QListWidgetItem *item : selection) {
            (item->data(PlaylistKindRole).toString() == QStringLiteral("queue") ? queues : playlists)++;
        }
        QStringList parts;
        if (playlists > 0) {
            parts << (playlists == 1 ? QStringLiteral("1 playlist") : QStringLiteral("%1 playlists").arg(playlists));
        }
        if (queues > 0) {
            parts << (queues == 1 ? QStringLiteral("1 saved queue") : QStringLiteral("%1 saved queues").arg(queues));
        }

        QMenu menu(this);
        menu.addSection(parts.join(QStringLiteral(" + ")));
        const bool coreSelection = usesCorePlaylists() && std::ranges::any_of(selection, [](const auto *entry) {
            return entry->data(PlaylistIdRole).toLongLong() > 0;
        });
        if (coreSelection) {
            QVector<qint64> playlistIds;
            bool hasItems = false;
            for (const auto *entry : selection) {
                const qint64 id = entry->data(PlaylistIdRole).toLongLong();
                if (id > 0) {
                    playlistIds.push_back(id);
                    if (m_playlists.value(id).itemCount > 0 || entry->data(PlaylistItemCountRole).toInt() > 0) {
                        hasItems = true;
                    }
                }
            }
            QAction *play = menu.addAction(QStringLiteral("Play"));
            play->setEnabled(hasItems);
            connect(play, &QAction::triggered, this, [this, playlistIds]() {
                const quint64 playRevision = beginPlayIntent();
                loadCorePlaylistTracks(playlistIds, [this, playRevision](QVector<Track> tracks) {
                    if (playRevision != *m_playIntentRevision) return;
                    if (!tracks.isEmpty()) emit corePlayRequested(std::move(tracks), 0, 0);
                }, playRevision);
            });
            QAction *addToQueue = menu.addAction(QStringLiteral("Add to queue"));
            addToQueue->setEnabled(hasItems);
            connect(addToQueue, &QAction::triggered, this, [this, playlistIds]() {
                loadCorePlaylistTracks(playlistIds, [this](QVector<Track> tracks) {
                    if (!tracks.isEmpty()) emit coreQueueRequested(std::move(tracks), false, false);
                });
            });
            QAction *playNext = menu.addAction(QStringLiteral("Play next"));
            playNext->setEnabled(hasItems);
            connect(playNext, &QAction::triggered, this, [this, playlistIds]() {
                loadCorePlaylistTracks(playlistIds, [this](QVector<Track> tracks) {
                    if (!tracks.isEmpty()) emit coreQueueRequested(std::move(tracks), true, false);
                });
            });
            menu.addSeparator();
            menu.addAction(QStringLiteral("Delete…"), this, &PlaylistView::deleteSelectedEntries);
            menu.exec(m_playlistList->viewport()->mapToGlobal(pos));
            return;
        }
        const QStringList paths = pathsForSelectorItems(selection);
        QAction *play = menu.addAction(QStringLiteral("Play"));
        play->setEnabled(!paths.isEmpty());
        connect(play, &QAction::triggered, this, [this, paths]() {
            beginPlayIntent();
            emit playPathsRequested(paths, 0);
        });
        QAction *addToQueue = menu.addAction(QStringLiteral("Add to queue"));
        addToQueue->setEnabled(!paths.isEmpty());
        connect(addToQueue, &QAction::triggered, this, [this, paths]() { emit addPathsToQueueRequested(paths); });
        QAction *playNext = menu.addAction(QStringLiteral("Play next"));
        playNext->setEnabled(!paths.isEmpty());
        connect(playNext, &QAction::triggered, this, [this, paths]() { emit playNextPathsRequested(paths); });
        menu.addSeparator();
        QAction *deleteAction = menu.addAction(QStringLiteral("Delete…"));
        connect(deleteAction, &QAction::triggered, this, &PlaylistView::deleteSelectedEntries);
        menu.exec(m_playlistList->viewport()->mapToGlobal(pos));
        return;
    }

    QMenu menu(this);
    const bool savedQueue = currentSelectionIsSavedQueue();
    const bool hasPlayableCollection = savedQueue || m_currentPlaylistId > 0;
    QAction *play = menu.addAction(QStringLiteral("Play"));
    play->setEnabled(hasPlayableCollection);
    connect(play, &QAction::triggered, this, &PlaylistView::playCurrentPlaylist);
    QAction *addToQueue = menu.addAction(QStringLiteral("Add to queue"));
    addToQueue->setEnabled(hasPlayableCollection);
    connect(addToQueue, &QAction::triggered, this, &PlaylistView::addCurrentPlaylistToQueue);
    QAction *playNext = menu.addAction(QStringLiteral("Play next"));
    playNext->setEnabled(hasPlayableCollection);
    connect(playNext, &QAction::triggered, this, &PlaylistView::playNextCurrentPlaylist);
    if (m_queueIsPlaylistSourced && hasPlayableCollection && !savedQueue) {
        QAction *playNextTemp = menu.addAction(QStringLiteral("Play next (don't save to playlist)"));
        connect(playNextTemp, &QAction::triggered, this, [this]() { enqueueCurrentPlaylist(true, true); });
        QAction *addToQueueTemp = menu.addAction(QStringLiteral("Add to queue (don't save to playlist)"));
        connect(addToQueueTemp, &QAction::triggered, this, [this]() { enqueueCurrentPlaylist(false, true); });
    }

    // Seed from the same track "Play" would start at: the first playable entry
    // in the selected playlist/saved queue. Omit entirely when nothing in the
    // collection resolves to a local library track.
    QString radioSeedPath;
    bool deferredCoreRadioSeed = false;
    if (savedQueue) {
        const QStringList paths = pathsForSavedQueue(m_currentQueueSnapshotId, nullptr);
        if (!paths.isEmpty()) {
            radioSeedPath = paths.first();
        }
    } else if (m_reader != nullptr && m_currentPlaylistId > 0) {
        if (usesCorePlaylists() && !hasFreshCoreItems(m_currentPlaylistId)) {
            deferredCoreRadioSeed = m_playlists.value(m_currentPlaylistId).itemCount > 0;
        } else {
            for (const PlaylistItem &playlistItem : m_playlistItems.value(m_currentPlaylistId)) {
                if (isPlayablePlaylistItem(playlistItem)) {
                    radioSeedPath = playlistItem.trackPath;
                    break;
                }
            }
        }
    }
    if (!radioSeedPath.isEmpty()) {
        QAction *startRadio = menu.addAction(QStringLiteral("Start Radio"));
        connect(startRadio, &QAction::triggered, this, [this, radioSeedPath]() {
            beginPlayIntent();
            emit startRadioRequested(QStringList{radioSeedPath});
        });
    } else if (deferredCoreRadioSeed) {
        const qint64 playlistId = m_currentPlaylistId;
        QAction *startRadio = menu.addAction(QStringLiteral("Start Radio"));
        connect(startRadio, &QAction::triggered, this, [this, playlistId]() {
            const quint64 playRevision = beginPlayIntent();
            loadCorePlaylistTracks({playlistId}, [this, playRevision](QVector<Track> tracks) {
                if (playRevision != *m_playIntentRevision) return;
                for (const Track &track : tracks) {
                    if (!track.path.isEmpty()) {
                        emit startRadioRequested(QStringList{track.path});
                        return;
                    }
                }
            }, playRevision);
        });
    }

    menu.addSeparator();
    QAction *addSong = menu.addAction(QStringLiteral("Add song…"));
    addSong->setEnabled(!savedQueue && m_currentPlaylistId > 0);
    connect(addSong, &QAction::triggered, this, &PlaylistView::addSongToCurrentPlaylist);
    addPlaylistImportAction(menu);
    if (!usesCorePlaylists()) {
        menu.addAction(QStringLiteral("Import playlist…"), this, &PlaylistView::importNewRequested);
    } else {
        auto *orders = menu.addAction(QStringLiteral("Inspect imported orders…"), this, &PlaylistView::inspectPortableOrders);
        orders->setEnabled(!savedQueue && m_currentPlaylistId > 0);
        menu.addAction(QStringLiteral("Export listener history…"), this, &PlaylistView::exportPortableHistory);
        menu.addAction(QStringLiteral("Export library bundle…"), this, &PlaylistView::exportPortableLibrary);
    }
    menu.addAction(QStringLiteral("New playlist…"), this, &PlaylistView::createPlaylist);
    QAction *rename = menu.addAction(QStringLiteral("Rename"));
    rename->setEnabled(!savedQueue && m_currentPlaylistId > 0);
    connect(rename, &QAction::triggered, this, &PlaylistView::renameCurrentPlaylist);
    QAction *exportAction = menu.addAction(QStringLiteral("Export…"));
    exportAction->setEnabled(!savedQueue && m_currentPlaylistId > 0);
    connect(exportAction, &QAction::triggered, this, &PlaylistView::exportCurrentPlaylist);
    QAction *deleteAction = menu.addAction(QStringLiteral("Delete"));
    deleteAction->setEnabled(!savedQueue && m_currentPlaylistId > 0);
    connect(deleteAction, &QAction::triggered, this, &PlaylistView::deleteCurrentPlaylist);
    // Transient: only for a playlist currently being filled by a drop-import.
    if (m_importingPlaylists.contains(m_currentPlaylistId)) {
        QAction *stopImport = menu.addAction(QStringLiteral("Stop import"));
        const qint64 importingId = m_currentPlaylistId;
        connect(stopImport, &QAction::triggered, this,
                [this, importingId]() { emit stopPlaylistImportRequested(importingId); });
    }
    QAction *deleteSavedQueue = menu.addAction(QStringLiteral("Delete saved queue"));
    deleteSavedQueue->setEnabled(savedQueue);
    connect(deleteSavedQueue, &QAction::triggered, this, [this]() {
        if (!m_currentQueueSnapshotId.isEmpty()) {
            emit deleteSavedQueueRequested(m_currentQueueSnapshotId);
        }
    });

    menu.exec(m_playlistList->viewport()->mapToGlobal(pos));
}

void PlaylistView::showItemMenu(const QPoint &pos)
{
    const QModelIndex index = m_itemTable->indexAt(pos);
    if (!index.isValid()) {
        QMenu menu(this);
        const bool savedQueue = currentSelectionIsSavedQueue();
        const bool hasPlayableCollection = savedQueue || m_currentPlaylistId > 0;
        QAction *addSong = menu.addAction(QStringLiteral("Add song…"));
        addSong->setEnabled(!savedQueue && m_currentPlaylistId > 0);
        connect(addSong, &QAction::triggered, this, &PlaylistView::addSongToCurrentPlaylist);
        addPlaylistImportAction(menu);
        QAction *playPlaylist = menu.addAction(QStringLiteral("Play playlist"));
        playPlaylist->setEnabled(hasPlayableCollection);
        connect(playPlaylist, &QAction::triggered, this, &PlaylistView::playCurrentPlaylist);
        menu.addAction(QStringLiteral("New playlist…"), this, &PlaylistView::createPlaylist);
        menu.exec(m_itemTable->viewport()->mapToGlobal(pos));
        return;
    }
    if (!m_itemTable->selectionModel()->isRowSelected(index.row(), QModelIndex())) {
        setCurrentItemRow(index.row());
    } else {
        m_itemTable->selectionModel()->setCurrentIndex(m_itemModel->index(index.row(), 0),
                                                        QItemSelectionModel::NoUpdate);
    }

    const PlaylistItem *item = itemForDisplayRow(index.row());
    const bool hasPlayableSelection = !selectedOnlyItemPaths().isEmpty();
    QMenu menu(this);
    const QStringList selectedPaths = selectedOnlyItemPaths();
    const auto allFlagged = [this, &selectedPaths](const QString &flag) -> std::optional<bool> {
        if (selectedPaths.isEmpty() || !m_trackFlagResolver) {
            return std::nullopt;
        }
        bool allTrue = true;
        for (const QString &path : selectedPaths) {
            if (path.isEmpty()) {
                return std::nullopt;
            }
            const std::optional<bool> value = m_trackFlagResolver(path, flag);
            if (!value.has_value()) {
                return std::nullopt;
            }
            allTrue = allTrue && *value;
        }
        return allTrue;
    };
    const auto setFlagForPaths = [this, selectedPaths](const QString &flag, bool on) {
        for (const QString &path : selectedPaths) {
            if (!path.isEmpty()) {
                emit trackFlagChanged(path, flag, on);
            }
        }
    };
    TrackMenuSections::Callbacks callbacks;
    if (item != nullptr && isPlayablePlaylistItem(*item)) {
        callbacks.playNow = [this]() { playCurrentItem(); };
    }
    if (hasPlayableSelection) {
        callbacks.playNext = [this]() { playNextSelectedItems(); };
        callbacks.addToQueue = [this]() { addSelectedItemsToQueue(); };
    }
    if (m_queueIsPlaylistSourced) {
        if (hasPlayableSelection) {
            callbacks.playNextTemporary = [this]() { enqueueSelectedItems(true, true); };
            callbacks.addToQueueTemporary = [this]() { enqueueSelectedItems(false, true); };
        }
    }
    if (hasPlayableSelection) {
        callbacks.startRadio = [this, selectedPaths]() { emit startRadioRequested(selectedPaths); };
    }
    if (hasPlayableSelection) {
        callbacks.addToPlaylist = [this]() { addSelectedItemsToPlaylist(); };
        callbacks.setNeverRadio = [setFlagForPaths](bool on) { setFlagForPaths(QStringLiteral("never_radio"), on); };
        callbacks.setNoLearn = [setFlagForPaths](bool on) { setFlagForPaths(QStringLiteral("no_learn"), on); };
        callbacks.copyPath = [selectedPaths]() { QGuiApplication::clipboard()->setText(joinedPaths(selectedPaths)); };
    }
    if (item != nullptr && isPlayablePlaylistItem(*item)) {
        callbacks.properties = [this, item]() {
            if (!item->occurrenceId.isEmpty()) {
                if (const auto track = m_trackCache.constFind(item->occurrenceId); track != m_trackCache.cend())
                    emit corePropertiesRequested(*track);
            } else {
                emit propertiesForPathRequested(item->trackPath);
            }
        };
    }
    TrackMenuSections::State state;
    state.trackCount = std::max(1, static_cast<int>(selectedPaths.size()));
    state.neverRadioChecked = allFlagged(QStringLiteral("never_radio"));
    state.noLearnChecked = allFlagged(QStringLiteral("no_learn"));
    TrackMenuSections::appendTrackSections(menu, callbacks, state);
    if (item && selectedPaths.size() <= 1) {
        if (const auto track = m_trackCache.constFind(item->occurrenceId); track != m_trackCache.cend())
            emit personalMenuRequested(menu, *track);
        else if (!item->recordingId.isEmpty()) {
            Track unresolved;
            unresolved.title = item->titleSnapshot;
            unresolved.localCatalogue.emplace().recording = item->recordingId;
            emit personalMenuRequested(menu, unresolved);
        }
    }

    if (!menu.actions().isEmpty() && !menu.actions().last()->isSeparator()) {
        menu.addSeparator();
    }
    if (usesCorePlaylists() && item && !item->recordingId.isEmpty()) {
        menu.addAction(QStringLiteral("Inspect recording matches…"), this,
            [this, recording = item->recordingId] { inspectPortableMatches(recording); });
    }
    QAction *edit = menu.addAction(QStringLiteral("Edit match"));
    edit->setEnabled(item != nullptr && !currentSelectionIsSavedQueue() && m_currentPlaylistId > 0);
    connect(edit, &QAction::triggered, this, &PlaylistView::editCurrentItem);
    if (item != nullptr && item->status == PlaylistItemStatus::Missing && !currentSelectionIsSavedQueue()) {
        menu.addSeparator();
        QAction *removeMissing = menu.addAction(QStringLiteral("Remove missing tracks from playlist"));
        connect(removeMissing, &QAction::triggered, this, &PlaylistView::removeSelectedMissingItems);
        QAction *removeAllMissing = menu.addAction(QStringLiteral("Remove all missing tracks from library"));
        connect(removeAllMissing, &QAction::triggered, this, [this]() {
            emit removeAllMissingTracksRequested();
        });
    }
    const bool hasMultiMatch = !usesCorePlaylists() && !currentSelectionIsSavedQueue() && m_currentPlaylistId > 0
        && std::any_of(m_items.cbegin(), m_items.cend(), [](const PlaylistItem &it) {
               return it.status == PlaylistItemStatus::MultiMatch;
           });
    if (hasMultiMatch) {
        menu.addSeparator();
        QAction *resolveMulti = menu.addAction(QStringLiteral("Resolve multi-matches (best guess)"));
        resolveMulti->setToolTip(QStringLiteral(
            "Pick each unresolved multi-match's top candidate and flag it as Approximate for a later glance."));
        connect(resolveMulti, &QAction::triggered, this, [this]() {
            emit resolveMultiMatchesRequested(m_currentPlaylistId);
        });
    }
    QAction *remove = menu.addAction(QStringLiteral("Remove selected"));
    remove->setEnabled(item != nullptr && !currentSelectionIsSavedQueue());
    connect(remove, &QAction::triggered, this, &PlaylistView::removeSelectedItems);

    menu.addSeparator();
    const bool editablePlaylist = !currentSelectionIsSavedQueue() && m_currentPlaylistId > 0;
    QAction *moveUp = menu.addAction(QStringLiteral("Move up"));
    moveUp->setEnabled(item != nullptr && editablePlaylist && m_itemModel->rowCount() > 1);
    connect(moveUp, &QAction::triggered, this, [this]() { moveSelectedItems(-1); });
    QAction *moveDown = menu.addAction(QStringLiteral("Move down"));
    moveDown->setEnabled(item != nullptr && editablePlaylist && m_itemModel->rowCount() > 1);
    connect(moveDown, &QAction::triggered, this, [this]() { moveSelectedItems(+1); });
    QAction *moveTop = menu.addAction(QStringLiteral("Move to top"));
    moveTop->setEnabled(item != nullptr && editablePlaylist && m_itemModel->rowCount() > 1);
    connect(moveTop, &QAction::triggered, this, &PlaylistView::moveSelectedItemsToTop);
    QAction *moveBottom = menu.addAction(QStringLiteral("Move to bottom"));
    moveBottom->setEnabled(item != nullptr && editablePlaylist && m_itemModel->rowCount() > 1);
    connect(moveBottom, &QAction::triggered, this, &PlaylistView::moveSelectedItemsToBottom);
    menu.addSeparator();
    QAction *cutAction = menu.addAction(QStringLiteral("Cut"));
    cutAction->setEnabled(item != nullptr && editablePlaylist);
    connect(cutAction, &QAction::triggered, this, &PlaylistView::cutSelectedItems);
    QAction *copyAction = menu.addAction(QStringLiteral("Copy"));
    copyAction->setEnabled(item != nullptr);
    connect(copyAction, &QAction::triggered, this, &PlaylistView::copySelectedItems);
    QAction *pasteAction = menu.addAction(QStringLiteral("Paste"));
    pasteAction->setEnabled(editablePlaylist && !TrackClipboard::instance().isEmpty());
    connect(pasteAction, &QAction::triggered, this, &PlaylistView::pasteItems);
    QAction *dedupeAction = menu.addAction(QStringLiteral("Remove duplicates"));
    dedupeAction->setEnabled(editablePlaylist && m_items.size() > 1);
    connect(dedupeAction, &QAction::triggered, this, &PlaylistView::deduplicateCurrentPlaylist);
    if (!m_undoStack.isEmpty() || !m_redoStack.isEmpty()) {
        menu.addSeparator();
        QAction *undoAction = menu.addAction(QStringLiteral("Undo"));
        undoAction->setEnabled(!m_undoStack.isEmpty());
        connect(undoAction, &QAction::triggered, this, &PlaylistView::undoLastChange);
        QAction *redoAction = menu.addAction(QStringLiteral("Redo"));
        redoAction->setEnabled(!m_redoStack.isEmpty());
        connect(redoAction, &QAction::triggered, this, &PlaylistView::redoLastChange);
    }

    menu.exec(m_itemTable->viewport()->mapToGlobal(pos));
}

void PlaylistView::showHeaderMenu(const QPoint &pos)
{
    QMenu menu(this);
    QSet<QString> visibleKeys = m_columnLayout->userVisibleColumns();
    for (const PlaylistColumnSpec &spec : playlistColumns) {
        QAction *action = menu.addAction(QString::fromLatin1(spec.label));
        action->setCheckable(true);
        const QString key = QString::fromLatin1(spec.key);
        action->setChecked(visibleKeys.contains(key));
        connect(action, &QAction::toggled, this, [this, key](bool checked) {
            QSet<QString> keys = m_columnLayout->userVisibleColumns();
            if (checked) {
                keys.insert(key);
            } else {
                keys.remove(key);
            }
            m_columnLayout->setUserVisibleColumns(keys);
            emit viewSettingsChanged();
        });
    }

    menu.addSeparator();
    QMenu *priorityMenu = menu.addMenu(QStringLiteral("Responsive priority"));
    for (const PlaylistColumnSpec &spec : playlistColumns) {
        const QString key = QString::fromLatin1(spec.key);
        QMenu *columnMenu = priorityMenu->addMenu(QString::fromLatin1(spec.label));
        auto *group = new QActionGroup(columnMenu);
        group->setExclusive(true);
        for (const ResponsiveColumnPriority priority : {ResponsiveColumnPriority::Keep,
                                                        ResponsiveColumnPriority::Normal,
                                                        ResponsiveColumnPriority::HideEarly}) {
            QAction *action = columnMenu->addAction(priorityLabel(priority));
            action->setCheckable(true);
            action->setActionGroup(group);
            action->setChecked(m_columnLayout->columnPriority(key) == priority);
            connect(action, &QAction::triggered, this, [this, key, priority]() {
                m_columnLayout->setColumnPriority(key, priority);
            });
        }
    }

    menu.addSeparator();
    QAction *responsiveOptions = menu.addAction(QStringLiteral("Responsive options…"));
    connect(responsiveOptions, &QAction::triggered, this, [this]() {
        ResponsiveColumnOptionsDialog dialog(m_columnLayout, playlistResponsiveOptions(), this);
        dialog.exec();
    });

    menu.addSeparator();
    QAction *resetLayout = menu.addAction(QStringLiteral("Reset table layout to defaults"));
    connect(resetLayout, &QAction::triggered, this, &PlaylistView::resetViewSettings);

    menu.exec(m_itemTable->horizontalHeader()->mapToGlobal(pos));
}

void PlaylistView::setCurrentItemRow(int row, int direction)
{
    m_itemTable->setCurrentNavigationRow(row, direction);
}

int PlaylistView::currentItemRow() const
{
    return m_itemTable->currentNavigationRow();
}

void PlaylistView::setNowPlaying(const QString &trackPath, qint64 sourcePlaylistId)
{
    if (m_nowPlayingPath == trackPath && m_nowPlayingPlaylistId == sourcePlaylistId) {
        return;
    }
    m_nowPlayingPath = trackPath;
    m_nowPlayingPlaylistId = sourcePlaylistId;
    updatePlayingHighlight();
}

bool PlaylistView::revealNowPlaying()
{
    if (m_nowPlayingPlaylistId <= 0 || m_nowPlayingPath.isEmpty()) {
        return false;
    }
    const auto focusPlayingRow = [this]() {
        for (int row = 0; row < m_itemModel->rowCount(); ++row) {
            const PlaylistItem *item = itemForDisplayRow(row);
            if (item == nullptr || item->trackPath != m_nowPlayingPath) {
                continue;
            }
            m_itemTable->setFocus(Qt::OtherFocusReason);
            setCurrentItemRow(row);
            if (m_itemTable->selectionModel() != nullptr) {
                m_itemTable->selectionModel()->select(m_itemModel->index(row, 0),
                                                      QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
            }
            m_itemTable->scrollTo(m_itemModel->index(row, 0), QAbstractItemView::PositionAtCenter);
            rememberTracklistViewState();
            return true;
        }
        return false;
    };
    if (m_currentPlaylistId != m_nowPlayingPlaylistId) {
        if (usesCorePlaylists()) {
            if (!m_playlists.contains(m_nowPlayingPlaylistId)) {
                return false;
            }
            m_afterItemsPlaylistId = m_nowPlayingPlaylistId;
            m_afterItemsReload = [focusPlayingRow] { focusPlayingRow(); };
            selectPlaylist(m_nowPlayingPlaylistId);
            return m_currentPlaylistId == m_nowPlayingPlaylistId;
        }
        selectPlaylist(m_nowPlayingPlaylistId);
    } else if (usesCorePlaylists() && !m_playlistItems.contains(m_nowPlayingPlaylistId)) {
        m_afterItemsPlaylistId = m_nowPlayingPlaylistId;
        m_afterItemsReload = [focusPlayingRow] { focusPlayingRow(); };
        reloadItems();
        return true;
    }
    return focusPlayingRow();
}

QString PlaylistView::tracklistViewStateKey() const
{
    if (!m_currentQueueSnapshotId.isEmpty()) {
        return QStringLiteral("queue:%1").arg(m_currentQueueSnapshotId);
    }
    if (usesCorePlaylists()) return corePlaylistId(m_currentPlaylistId);
    return m_currentPlaylistId > 0 ? QStringLiteral("playlist:%1").arg(m_currentPlaylistId) : QString();
}

void PlaylistView::rememberTracklistViewState()
{
    const QString key = tracklistViewStateKey();
    if (key.isEmpty() || key != m_loadedTracklistStateKey || m_itemModel == nullptr || m_itemTable == nullptr) {
        return;
    }
    m_tracklistViewStates.insert(key, TableViewState::capture(*m_itemTable));
}

void PlaylistView::updatePlayingHighlight()
{
    // Only mark a row when the on-screen playlist is the one feeding the queue.
    // Match by path: the canonical case is one row per track, and a duplicate path
    // simply tints every copy — acceptable and far cheaper than threading the
    // queue index back through to a playlist ordinal.
    int playingRow = -1;
    if (m_nowPlayingPlaylistId > 0 && m_nowPlayingPlaylistId == m_currentPlaylistId
        && !m_nowPlayingPath.isEmpty()) {
        for (int row = 0; row < m_itemModel->rowCount(); ++row) {
            if (const PlaylistItem *item = itemForDisplayRow(row);
                item != nullptr && item->trackPath == m_nowPlayingPath) {
                playingRow = row;
                break;
            }
        }
    }
    if (auto *denseDelegate = qobject_cast<DenseTableDelegate *>(m_itemTable->itemDelegate())) {
        denseDelegate->setPlayingRow(playingRow);
    }
    if (m_ratingDelegate != nullptr) {
        m_ratingDelegate->setPlayingRow(playingRow);
    }
    static_cast<PlaylistItemTableView *>(m_itemTable)->setCurrentPlayingRow(playingRow);
    m_itemTable->viewport()->update();
}

void PlaylistView::setHoveredItemRow(int row)
{
    if (m_itemHoveredRow == row) {
        return;
    }
    const int previous = m_itemHoveredRow;
    m_itemHoveredRow = row;
    if (auto *denseDelegate = qobject_cast<DenseTableDelegate *>(m_itemTable->itemDelegate())) {
        denseDelegate->setHoveredRow(row);
    }
    if (m_ratingDelegate != nullptr) {
        m_ratingDelegate->setHoveredRow(row);
    }
    if (previous >= 0) {
        const QRect rect = m_itemTable->visualRect(m_itemModel->index(previous, 0));
        m_itemTable->viewport()->update(QRect(0, rect.top(), m_itemTable->viewport()->width(), rect.height()));
    }
    if (row >= 0) {
        const QRect rect = m_itemTable->visualRect(m_itemModel->index(row, 0));
        m_itemTable->viewport()->update(QRect(0, rect.top(), m_itemTable->viewport()->width(), rect.height()));
    }
}

QVector<qint64> PlaylistView::displayedItemIds() const
{
    QVector<qint64> ids;
    ids.reserve(m_itemModel->rowCount());
    for (int row = 0; row < m_itemModel->rowCount(); ++row) {
        if (const PlaylistItem *item = itemForDisplayRow(row)) {
            ids.push_back(item->id);
        }
    }
    return ids;
}

void PlaylistView::pushUndoSnapshot()
{
    if (m_reader == nullptr || m_currentPlaylistId <= 0) {
        return;
    }
    constexpr int kMaxUndo = 50;
    m_undoStack.push_back({m_currentPlaylistId, m_items});
    if (m_undoStack.size() > kMaxUndo) {
        m_undoStack.removeFirst();
    }
    m_redoStack.clear();
}

void PlaylistView::undoLastChange()
{
    if (m_reader == nullptr || m_undoStack.isEmpty() || m_writePending) {
        return;
    }
    if (usesCorePlaylists()) {
        const UndoSnapshot snapshot = m_undoStack.last();
        const QVector<PlaylistItem> currentItems = snapshot.playlistId == m_currentPlaylistId
            ? m_items : m_playlistItems.value(snapshot.playlistId);
        std::vector<std::string> order;
        for (const auto &item : snapshot.items) order.push_back(item.occurrenceId.toStdString());
        writeCorePlaylist({RestorePlaylistOccurrences{corePlaylistId(snapshot.playlistId).toStdString(), std::move(order)}},
            [this, playlistId = snapshot.playlistId, currentItems](const QString &) {
                if (!m_undoStack.isEmpty()) m_undoStack.removeLast();
                m_redoStack.push_back({playlistId, currentItems});
                if (m_redoStack.size() > 50) m_redoStack.removeFirst();
            });
        return;
    }
    const UndoSnapshot snapshot = m_undoStack.takeLast();
    const QVector<PlaylistItem> currentItems = snapshot.playlistId == m_currentPlaylistId
        ? m_items : m_playlistItems.value(snapshot.playlistId);
    m_redoStack.push_back({snapshot.playlistId, currentItems});
    if (m_redoStack.size() > 50) m_redoStack.removeFirst();
    restorePlaylistItems(snapshot.playlistId, snapshot.items);
}

void PlaylistView::redoLastChange()
{
    if (m_reader == nullptr || m_redoStack.isEmpty() || m_writePending) {
        return;
    }
    if (usesCorePlaylists()) {
        const UndoSnapshot snapshot = m_redoStack.last();
        const QVector<PlaylistItem> currentItems = snapshot.playlistId == m_currentPlaylistId
            ? m_items : m_playlistItems.value(snapshot.playlistId);
        std::vector<std::string> order;
        for (const auto &item : snapshot.items) order.push_back(item.occurrenceId.toStdString());
        writeCorePlaylist({RestorePlaylistOccurrences{corePlaylistId(snapshot.playlistId).toStdString(), std::move(order)}},
            [this, playlistId = snapshot.playlistId, currentItems](const QString &) {
                if (!m_redoStack.isEmpty()) m_redoStack.removeLast();
                m_undoStack.push_back({playlistId, currentItems});
                if (m_undoStack.size() > 50) m_undoStack.removeFirst();
            });
        return;
    }
    const UndoSnapshot snapshot = m_redoStack.takeLast();
    const QVector<PlaylistItem> currentItems = snapshot.playlistId == m_currentPlaylistId
        ? m_items : m_playlistItems.value(snapshot.playlistId);
    m_undoStack.push_back({snapshot.playlistId, currentItems});
    if (m_undoStack.size() > 50) m_undoStack.removeFirst();
    restorePlaylistItems(snapshot.playlistId, snapshot.items);
}

QVector<int> PlaylistView::selectedItemDisplayRows() const
{
    QVector<int> rows;
    if (m_itemTable == nullptr || m_itemModel == nullptr) {
        return rows;
    }
    const QModelIndexList selected = m_itemTable->selectionModel() != nullptr
        ? m_itemTable->selectionModel()->selectedRows(0)
        : QModelIndexList();
    if (selected.isEmpty()) {
        if (currentItemRow() >= 0) {
            rows.push_back(currentItemRow());
        }
    } else {
        rows.reserve(selected.size());
        for (const QModelIndex &index : selected) {
            rows.push_back(index.row());
        }
    }
    std::sort(rows.begin(), rows.end());
    rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
    rows.erase(std::remove_if(rows.begin(), rows.end(), [this](int row) {
        return row < 0 || row >= m_itemModel->rowCount();
    }), rows.end());
    return rows;
}

QVector<Track> PlaylistView::selectedTracksForClipboard() const
{
    const QVector<int> rows = selectedItemDisplayRows();
    QVector<Track> tracks;
    tracks.reserve(rows.size());
    for (int row : rows) {
        const PlaylistItem *item = itemForDisplayRow(row);
        if (item == nullptr) {
            continue;
        }
        if (!item->occurrenceId.isEmpty()) {
            if (const auto cached = m_trackCache.constFind(item->occurrenceId); cached != m_trackCache.cend()) {
                tracks.push_back(*cached);
                continue;
            }
        }
        Track track;
        track.path = item->trackPath;
        track.title = item->titleSnapshot;
        track.artistName = item->artistSnapshot;
        track.albumTitle = item->albumSnapshot;
        track.durationMs = item->durationMs;
        track.rating0To100 = item->fileRating0To100;
        track.effectiveRating0To100 = item->effectiveRating0To100;
        track.missing = item->status == PlaylistItemStatus::Missing;
        track.localCatalogue = item->localCatalogue;
        track.localFile = item->localFile;
        if (!track.localCatalogue && !item->recordingId.isEmpty()) {
            track.localCatalogue.emplace().recording = item->recordingId;
        }
        if (!track.localFile && !item->boundSourceId.isEmpty()) {
            track.localFile.emplace().id = item->boundSourceId;
        }
        tracks.push_back(std::move(track));
    }
    return tracks;
}

void PlaylistView::moveSelectedItemsToTop()
{
    if (currentSelectionIsSavedQueue() || m_itemModel == nullptr || m_itemModel->rowCount() <= 1) {
        return;
    }
    moveItemsToIndex(selectedItemDisplayRows(), 0);
}

void PlaylistView::moveSelectedItemsToBottom()
{
    if (currentSelectionIsSavedQueue() || m_itemModel == nullptr || m_itemModel->rowCount() <= 1) {
        return;
    }
    moveItemsToIndex(selectedItemDisplayRows(), m_itemModel->rowCount());
}

void PlaylistView::copySelectedItems()
{
    const QVector<Track> tracks = selectedTracksForClipboard();
    if (!tracks.isEmpty()) {
        TrackClipboard::instance().setTracks(tracks, /*cut=*/false);
    }
}

void PlaylistView::cutSelectedItems()
{
    if (currentSelectionIsSavedQueue() || m_currentPlaylistId <= 0) {
        return;
    }
    const QVector<Track> tracks = selectedTracksForClipboard();
    if (tracks.isEmpty()) {
        return;
    }
    TrackClipboard::instance().setTracks(tracks, /*cut=*/true);
    removeSelectedItems();
}

void PlaylistView::pasteItems()
{
    if (m_reader == nullptr || m_currentPlaylistId <= 0 || currentSelectionIsSavedQueue()
        || m_writePending || TrackClipboard::instance().isEmpty()) {
        return;
    }
    const QVector<Track> clipboardTracks = TrackClipboard::instance().tracks();
    const int insertAfter = currentItemRow();
    const qint64 playlistId = m_currentPlaylistId;

    if (usesCorePlaylists()) {
        if (!m_coreClient || m_writePending) return;
        std::vector<PlaylistOccurrenceInput> inputs;
        inputs.reserve(static_cast<std::size_t>(clipboardTracks.size()));
        for (const Track &track : clipboardTracks) {
            if (!track.localCatalogue || track.localCatalogue->recording.isEmpty()) {
                continue;
            }
            const auto display = track.persistedDisplayFields(Track::Destination::Private);
            PlaylistItem item;
            item.trackPath = track.path;
            item.titleSnapshot = display.title.isEmpty() ? track.filename : display.title;
            item.artistSnapshot = display.artistName.isEmpty() ? display.albumArtistName : display.artistName;
            item.albumSnapshot = display.albumTitle;
            item.durationMs = display.durationMs;
            item.recordingId = track.localCatalogue->recording;
            item.localCatalogue = track.localCatalogue;
            if (track.localFile) {
                item.boundSourceId = track.localFile->id;
                item.localFile = track.localFile;
            } else {
                if (!track.extensionListingId.isEmpty())
                    item.boundSourceId = track.extensionListingId;
                item.extensionListing = track.extensionListing;
            }
            item.addedAt = QDateTime::currentSecsSinceEpoch();
            inputs.push_back(LocalCatalogue::playlistInput(item));
        }
        if (inputs.empty()) {
            emit playlistNotice(QStringLiteral("Clipboard tracks must be in the Core library to paste into this playlist"));
            return;
        }
        const std::string playlistCore = corePlaylistId(playlistId).toStdString();
        const UndoSnapshot before{playlistId, m_items};
        std::vector<std::string> baseOrder;
        baseOrder.reserve(static_cast<std::size_t>(m_items.size()));
        for (const PlaylistItem &existing : m_items) {
            baseOrder.push_back(existing.occurrenceId.toStdString());
        }
        const int insertAt = (m_sortKey == SortKey::Ordinal && !m_sortDescending && insertAfter >= 0
                              && insertAfter + 1 < static_cast<int>(baseOrder.size()))
            ? insertAfter + 1
            : static_cast<int>(baseOrder.size());
        m_writePending = true;
        m_coreWritePending = true;
        m_coreClient->submitPlaylist(this, {AppendPlaylistOccurrences{playlistCore, std::move(inputs)}},
            [this, playlistCore, before, baseOrder = std::move(baseOrder), insertAt]
            (QString, QStringList appendedIds, QString error) mutable {
                if (!error.isEmpty()) {
                    m_coreWritePending = false;
                    m_writePending = false;
                    emit playlistNotice(error);
                    return;
                }
                const auto finishUndo = [this, before] {
                    m_undoStack.push_back(before);
                    if (m_undoStack.size() > 50) m_undoStack.removeFirst();
                    m_redoStack.clear();
                };
                if (insertAt < static_cast<int>(baseOrder.size()) && !appendedIds.isEmpty()) {
                    std::vector<std::string> reordered;
                    reordered.reserve(baseOrder.size() + static_cast<std::size_t>(appendedIds.size()));
                    for (int i = 0; i < insertAt; ++i) reordered.push_back(baseOrder[static_cast<std::size_t>(i)]);
                    for (const QString &id : appendedIds) reordered.push_back(id.toStdString());
                    for (int i = insertAt; i < static_cast<int>(baseOrder.size()); ++i) reordered.push_back(baseOrder[static_cast<std::size_t>(i)]);
                    m_coreClient->submitPlaylist(this, {ReorderPlaylistOccurrences{playlistCore, std::move(reordered)}},
                        [this, finishUndo](QString, QStringList, QString reorderError) {
                            m_coreWritePending = false;
                            if (!reorderError.isEmpty()) {
                                m_writePending = false;
                                emit playlistNotice(reorderError);
                                return;
                            }
                            finishUndo();
                            reloadPlaylists();
                        });
                    return;
                }
                m_coreWritePending = false;
                finishUndo();
                reloadPlaylists();
            });
        return;
    }

    pushUndoSnapshot();
    const bool insertMid = m_sortKey == SortKey::Ordinal && !m_sortDescending && insertAfter >= 0;
    const QVector<qint64> existingIds = displayedItemIds();
    const int insertAt = insertMid
        ? std::clamp(insertAfter + 1, 0, static_cast<int>(existingIds.size()))
        : static_cast<int>(existingIds.size());
    writePlaylist([playlistId, clipboardTracks, existingIds, insertAt](PlaylistDatabase &db, QString &error) {
        QVector<qint64> newIds;
        newIds.reserve(clipboardTracks.size());
        for (const Track &track : clipboardTracks) {
            const auto display = track.persistedDisplayFields(Track::Destination::Private);
            PlaylistItem item;
            item.playlistId = playlistId;
            item.trackPath = track.path;
            item.titleSnapshot = display.title.isEmpty() ? track.filename : display.title;
            item.artistSnapshot = display.artistName.isEmpty() ? display.albumArtistName : display.artistName;
            item.albumSnapshot = display.albumTitle;
            item.durationMs = display.durationMs;
            item.status = track.missing ? PlaylistItemStatus::Missing : PlaylistItemStatus::Matched;
            item.fileRating0To100 = track.rating0To100;
            item.effectiveRating0To100 = track.effectiveRating0To100;
            const qint64 addedId = db.addItem(playlistId, item);
            if (addedId <= 0) {
                error = db.lastError();
                return false;
            }
            newIds.push_back(addedId);
        }
        if (insertAt < existingIds.size() && !newIds.isEmpty()) {
            QVector<qint64> desired;
            desired.reserve(existingIds.size() + newIds.size());
            desired += existingIds.mid(0, insertAt);
            desired += newIds;
            desired += existingIds.mid(insertAt);
            if (!db.reorderItems(playlistId, desired)) {
                error = db.lastError();
                return false;
            }
        }
        return true;
    }, [this, playlistId] { emit playlistItemsChanged(playlistId); });
}

void PlaylistView::deduplicateCurrentPlaylist()
{
    if (m_reader == nullptr || m_currentPlaylistId <= 0 || currentSelectionIsSavedQueue()
        || m_writePending || m_items.size() <= 1) {
        return;
    }
    QSet<QString> seen;
    QVector<PlaylistItem> duplicates;
    for (const PlaylistItem &item : m_items) {
        const QString key = !item.recordingId.isEmpty()
            ? QStringLiteral("rec:") + item.recordingId
            : (!item.trackPath.isEmpty()
                   ? QStringLiteral("path:") + item.trackPath
                   : QStringLiteral("meta:") + item.titleSnapshot + QLatin1Char('|') + item.artistSnapshot);
        if (seen.contains(key)) {
            duplicates.push_back(item);
        } else {
            seen.insert(key);
        }
    }
    if (duplicates.isEmpty()) {
        emit playlistNotice(QStringLiteral("No duplicate tracks in playlist"));
        return;
    }
    const int removedCount = static_cast<int>(duplicates.size());
    if (usesCorePlaylists()) {
        std::vector<std::string> occurrences;
        occurrences.reserve(static_cast<std::size_t>(duplicates.size()));
        for (const PlaylistItem &item : duplicates) {
            occurrences.push_back(item.occurrenceId.toStdString());
        }
        writeCorePlaylist({RemovePlaylistOccurrences{corePlaylistId(m_currentPlaylistId).toStdString(), std::move(occurrences)}},
            [this, removedCount](const QString &) {
                emit playlistNotice(removedCount == 1
                    ? QStringLiteral("Removed 1 duplicate track from playlist")
                    : QStringLiteral("Removed %1 duplicate tracks from playlist").arg(removedCount));
            });
        return;
    }
    pushUndoSnapshot();
    std::sort(duplicates.begin(), duplicates.end(),
              [](const PlaylistItem &a, const PlaylistItem &b) { return a.ordinal > b.ordinal; });
    const qint64 playlistId = m_currentPlaylistId;
    writePlaylist([duplicates](PlaylistDatabase &db, QString &error) {
        for (const PlaylistItem &item : duplicates) {
            if (!db.removeItem(item.id)) {
                error = db.lastError();
                return false;
            }
        }
        return true;
    }, [this, playlistId, removedCount] {
        emit playlistItemsChanged(playlistId);
        emit playlistNotice(removedCount == 1
            ? QStringLiteral("Removed 1 duplicate track from playlist")
            : QStringLiteral("Removed %1 duplicate tracks from playlist").arg(removedCount));
    });
}

void PlaylistView::restorePlaylistItems(qint64 playlistId, const QVector<PlaylistItem> &snapshot)
{
    if (m_reader == nullptr || playlistId <= 0) {
        return;
    }
    writePlaylist([playlistId, snapshot](PlaylistDatabase &db, QString &error) {
    const QVector<PlaylistItem> current = db.items(playlistId);
    QSet<qint64> currentIds;
    for (const PlaylistItem &item : current) {
        currentIds.insert(item.id);
    }
    QSet<qint64> snapshotIds;
    for (const PlaylistItem &item : snapshot) {
        snapshotIds.insert(item.id);
    }
    // Rebuild the snapshot order, re-adding any rows that were removed since (they
    // come back with fresh ids, but identical data — see addItem).
    QVector<qint64> desired;
    desired.reserve(snapshot.size());
    for (const PlaylistItem &item : snapshot) {
        qint64 id = item.id;
        if (!currentIds.contains(id)) {
            id = db.addItem(playlistId, item);
            if (id <= 0) {
                error = db.lastError(); return false;
            }
        }
        desired.push_back(id);
    }
    // Drop anything added after the snapshot (undoing an addition).
    for (const PlaylistItem &item : current) {
        if (!snapshotIds.contains(item.id)) {
            if (!db.removeItem(item.id)) { error = db.lastError(); return false; }
        }
    }
    if (!db.reorderItems(playlistId, desired)) { error = db.lastError(); return false; }
    return true;
    }, [this, playlistId] { selectPlaylist(playlistId); emit playlistItemsChanged(playlistId); });
}

void PlaylistView::moveSelectedItems(int delta)
{
    if (m_reader == nullptr || m_currentPlaylistId <= 0 || delta == 0 || m_itemModel->rowCount() <= 1) {
        return;
    }
    if (m_sortKey != SortKey::Ordinal || m_sortDescending) {
        m_sortKey = SortKey::Ordinal;
        m_sortDescending = false;
        populateItems();
        emit viewSettingsChanged();
    }

    QVector<int> rows;
    const QModelIndexList selected = m_itemTable->selectionModel() != nullptr
        ? m_itemTable->selectionModel()->selectedRows(0)
        : QModelIndexList();
    if (selected.isEmpty()) {
        rows.push_back(currentItemRow());
    } else {
        rows.reserve(selected.size());
        for (const QModelIndex &index : selected) {
            rows.push_back(index.row());
        }
    }
    std::sort(rows.begin(), rows.end());
    rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
    rows.erase(std::remove_if(rows.begin(), rows.end(), [this](int row) {
        return row < 0 || row >= m_itemModel->rowCount();
    }), rows.end());
    if (rows.isEmpty()) {
        return;
    }
    if (delta < 0 && rows.first() == 0) {
        return;
    }
    if (delta > 0 && rows.last() == m_itemModel->rowCount() - 1) {
        return;
    }

    QVector<qint64> ids = displayedItemIds();
    if (delta < 0) {
        for (int row : rows) {
            ids.swapItemsAt(row, row - 1);
        }
    } else {
        for (auto it = rows.crbegin(); it != rows.crend(); ++it) {
            const int row = *it;
            ids.swapItemsAt(row, row + 1);
        }
    }
    if (usesCorePlaylists()) {
        const auto playlist = corePlaylistId(m_currentPlaylistId).toStdString();
        writeCorePlaylist({ReorderPlaylistOccurrences{playlist, coreOrder(ids)}});
        return;
    }
    pushUndoSnapshot();
    const int current = std::clamp(currentItemRow() + delta, 0, m_itemModel->rowCount() - 1);
    const qint64 playlistId = m_currentPlaylistId;
    writePlaylist([playlistId, ids](PlaylistDatabase &db, QString &error) {
        if (db.reorderItems(playlistId, ids)) return true;
        error = db.lastError(); return false;
    }, [this, current, delta, playlistId] {
    setCurrentItemRow(current, delta);
    emit playlistItemsChanged(playlistId);
    });
}

void PlaylistView::moveItemsToIndex(const QVector<int> &rows, int destinationRow)
{
    if (m_reader == nullptr || m_currentPlaylistId <= 0 || rows.isEmpty() || m_itemModel->rowCount() <= 1) {
        return;
    }
    // Reordering is only meaningful against the canonical ordinal order; a drag
    // while a display sort is active falls back to it first (mirrors the keyboard
    // Shift+n/p path).
    if (m_sortKey != SortKey::Ordinal || m_sortDescending) {
        m_sortKey = SortKey::Ordinal;
        m_sortDescending = false;
        populateItems();
        emit viewSettingsChanged();
    }

    QVector<qint64> ids = displayedItemIds();
    const int count = static_cast<int>(ids.size());
    QSet<int> moving;
    for (int row : rows) {
        if (row >= 0 && row < count) {
            moving.insert(row);
        }
    }
    if (moving.isEmpty()) {
        return;
    }
    // Pull the dragged ids out (keeping their relative order), then splice them
    // back in at the insertion point, adjusted for rows removed from above it.
    QVector<qint64> movingIds;
    QVector<qint64> rest;
    movingIds.reserve(moving.size());
    rest.reserve(count - moving.size());
    int removedBefore = 0;
    for (int i = 0; i < count; ++i) {
        if (moving.contains(i)) {
            movingIds.push_back(ids.at(i));
            if (i < destinationRow) {
                ++removedBefore;
            }
        } else {
            rest.push_back(ids.at(i));
        }
    }
    const int insertAt = std::clamp(destinationRow - removedBefore, 0, static_cast<int>(rest.size()));
    if (movingIds == ids.mid(insertAt, movingIds.size())) {
        return;  // already in place — nothing to do
    }

    QVector<qint64> reordered;
    reordered.reserve(count);
    reordered += rest.mid(0, insertAt);
    reordered += movingIds;
    reordered += rest.mid(insertAt);
    if (usesCorePlaylists()) {
        const auto playlist = corePlaylistId(m_currentPlaylistId).toStdString();
        writeCorePlaylist({ReorderPlaylistOccurrences{playlist, coreOrder(reordered)}});
        return;
    }
    pushUndoSnapshot();
    const qint64 playlistId = m_currentPlaylistId;
    writePlaylist([playlistId, reordered](PlaylistDatabase &db, QString &error) {
        if (db.reorderItems(playlistId, reordered)) return true;
        error = db.lastError(); return false;
    }, [this, insertAt, movingIds, playlistId] {

    // Park the cursor on the first moved row and select the moved block so it
    // stays visible and chainable.
    setCurrentItemRow(insertAt, 0);
    if (m_itemTable->selectionModel() != nullptr && movingIds.size() > 1) {
        const int lastRow = insertAt + static_cast<int>(movingIds.size()) - 1;
        QItemSelection selection(m_itemModel->index(insertAt, 0),
                                 m_itemModel->index(lastRow, m_itemModel->columnCount() - 1));
        m_itemTable->selectionModel()->select(selection, QItemSelectionModel::ClearAndSelect);
    }
    emit playlistItemsChanged(playlistId);
    });
}

void PlaylistView::updatePaneFocus()
{
    const bool itemActive = m_itemTable->hasFocus();
    m_itemTable->setMainPanelActive(itemActive);
    const bool listActive = !itemActive;
    for (int row = 0; row < m_playlistList->count(); ++row) {
        m_playlistList->item(row)->setData(PlaylistListActiveRole, listActive);
    }
    m_playlistList->viewport()->update();
}

void PlaylistView::applyPlaylistRowHeights()
{
    for (int row = 0; row < m_playlistList->count(); ++row) {
        QListWidgetItem *item = m_playlistList->item(row);
        if (item->data(PlaylistSpacerRole).toBool()) {
            item->setSizeHint(QSize(0, 0));
            continue;
        }
        if (item->data(PlaylistSeparatorRole).toBool()) {
            item->setSizeHint(QSize(0, 20));
            continue;
        }
        const bool hasMetadata = !item->data(PlaylistMetaRole).toString().isEmpty();
        item->setSizeHint(QSize(0, hasMetadata ? m_playlistRowHeight + 18 : m_playlistRowHeight));
    }
    updateSavedQueueSpacerHeight();
}

void PlaylistView::updateSavedQueueSpacerHeight()
{
    if (m_playlistList == nullptr) {
        return;
    }
    QListWidgetItem *spacer = nullptr;
    int usedHeight = 0;
    for (int row = 0; row < m_playlistList->count(); ++row) {
        QListWidgetItem *item = m_playlistList->item(row);
        if (item->data(PlaylistSpacerRole).toBool()) {
            spacer = item;
            continue;
        }
        if (item->isHidden()) {
            continue;  // folded-away saved queues take no space
        }
        usedHeight += std::max(0, item->sizeHint().height());
    }
    if (spacer == nullptr) {
        return;
    }
    const int extra = std::max(0, m_playlistList->viewport()->height() - usedHeight - 2);
    spacer->setSizeHint(QSize(0, extra));
}

void PlaylistView::setQueueGroupFolded(const QString &groupKey, bool folded)
{
    if (groupKey.isEmpty()) {
        return;
    }
    if (folded) {
        m_unfoldedQueueGroups.remove(groupKey);
    } else {
        m_unfoldedQueueGroups.insert(groupKey);
    }
    int entryCount = 0;
    QListWidgetItem *separator = nullptr;
    for (int row = 0; row < m_playlistList->count(); ++row) {
        QListWidgetItem *item = m_playlistList->item(row);
        if (item->data(PlaylistGroupRole).toString() != groupKey) {
            continue;
        }
        if (item->data(PlaylistSeparatorRole).toBool()) {
            separator = item;
        } else {
            item->setHidden(folded);
            ++entryCount;
        }
    }
    if (separator != nullptr) {
        // Re-derive the base title from the item text (the painted name role
        // carries the chevron + count decoration).
        separator->setData(PlaylistNameRole, queueGroupHeaderText(separator->text(), entryCount, folded));
    }
    // Folding away the selected queue would leave the cursor on an invisible
    // row; park it on the nearest visible entry above instead.
    QListWidgetItem *current = m_playlistList->currentItem();
    if (current != nullptr && current->isHidden()) {
        m_playlistList->setCurrentRow(
            nextSelectablePlaylistRow(m_playlistList, m_playlistList->row(current), -1));
    }
    updateSavedQueueSpacerHeight();
    m_playlistList->viewport()->update();
    emit viewSettingsChanged();
}

void PlaylistView::toggleQueueGroupFold(const QString &groupKey)
{
    if (!groupKey.isEmpty()) {
        setQueueGroupFolded(groupKey, m_unfoldedQueueGroups.contains(groupKey));
    }
}

QString PlaylistView::selectorMetadataForPlaylist(const Playlist &playlist) const
{
    switch (m_selectorMetadata) {
    case SelectorMetadata::CreatedAt:
        return timestampMetadata(playlist.createdAt, m_selectorDateFormat);
    case SelectorMetadata::UpdatedAt:
        return timestampMetadata(playlist.updatedAt, m_selectorDateFormat);
    case SelectorMetadata::Comment:
        return playlist.comment;
    case SelectorMetadata::None:
        break;
    }
    return {};
}

QString PlaylistView::selectorMetadataForSavedQueue(const SavedQueuePlaylistEntry &queue) const
{
    switch (m_selectorMetadata) {
    case SelectorMetadata::CreatedAt:
    case SelectorMetadata::UpdatedAt:
        return timestampMetadata(queue.savedAt, m_selectorDateFormat);
    case SelectorMetadata::Comment:
    case SelectorMetadata::None:
        break;
    }
    return {};
}

void PlaylistView::createPlaylist()
{
    if (m_reader == nullptr) {
        return;
    }
    bool ok = false;
    const QString name = QInputDialog::getText(this, QStringLiteral("New playlist"),
                                               QStringLiteral("Name:"), QLineEdit::Normal,
                                               QStringLiteral("New playlist"), &ok)
                             .trimmed();
    if (!ok || name.isEmpty()) {
        return;
    }
    if (usesCorePlaylists()) {
        writeCorePlaylist({CreatePlaylist{name.toStdString(), {}}}, [this](const QString &id) { selectCoreOccurrence(id, {}); });
        return;
    }
    auto id = std::make_shared<qint64>(0);
    writePlaylist([name, id](PlaylistDatabase &db, QString &error) {
        *id = db.createPlaylist(name);
        if (*id > 0) return true;
        error = db.lastError(); return false;
    }, [this, id] { selectPlaylist(*id); });
}

void PlaylistView::renameCurrentPlaylist()
{
    if (m_reader == nullptr || m_currentPlaylistId <= 0) {
        return;
    }
    const Playlist playlist = m_playlists.value(m_currentPlaylistId);
    bool ok = false;
    const QString name = QInputDialog::getText(this, QStringLiteral("Rename playlist"),
                                               QStringLiteral("Name:"), QLineEdit::Normal,
                                               playlist.name, &ok)
                             .trimmed();
    if (!ok || name.isEmpty()) {
        return;
    }
    const qint64 playlistId = m_currentPlaylistId;
    if (usesCorePlaylists()) {
        writeCorePlaylist({UpdatePlaylist{playlist.coreId.toStdString(), name.toStdString(), {}}});
        return;
    }
    writePlaylist([playlistId, name](PlaylistDatabase &db, QString &error) {
        if (db.renamePlaylist(playlistId, name)) return true;
        error = db.lastError(); return false;
    });
}

void PlaylistView::editCurrentPlaylistComment()
{
    if (m_reader == nullptr || m_currentPlaylistId <= 0) {
        return;
    }
    const Playlist playlist = m_playlists.value(m_currentPlaylistId);
    bool ok = false;
    const QString comment = QInputDialog::getMultiLineText(this, QStringLiteral("Playlist comment"),
                                                           QStringLiteral("Comment for \"%1\":").arg(playlist.name),
                                                           playlist.comment, &ok);
    if (!ok) {
        return;
    }
    const qint64 playlistId = m_currentPlaylistId;
    if (usesCorePlaylists()) {
        writeCorePlaylist({UpdatePlaylist{playlist.coreId.toStdString(), {}, comment.trimmed().toStdString()}});
        return;
    }
    writePlaylist([playlistId, comment](PlaylistDatabase &db, QString &error) {
        if (db.setPlaylistComment(playlistId, comment.trimmed())) return true;
        error = db.lastError(); return false;
    });
}

void PlaylistView::editCurrentItemComment()
{
    const PlaylistItem *current = itemForDisplayRow(currentItemRow());
    if (m_reader == nullptr || current == nullptr || m_currentPlaylistId <= 0) {
        return;
    }
    PlaylistItem item = *current;
    const QString label = item.titleSnapshot.isEmpty() ? item.trackPath : item.titleSnapshot;
    bool ok = false;
    const QString comment = QInputDialog::getMultiLineText(this, QStringLiteral("Item comment"),
                                                           QStringLiteral("Comment for \"%1\":").arg(label),
                                                           item.comment, &ok);
    if (!ok) {
        return;
    }
    item.comment = comment.trimmed();
    if (usesCorePlaylists()) {
        writeCorePlaylist({UpdatePlaylistOccurrence{corePlaylistId(item.playlistId).toStdString(),
            item.occurrenceId.toStdString(), LocalCatalogue::playlistInput(item)}});
        return;
    }
    writePlaylist([item](PlaylistDatabase &db, QString &error) {
        if (db.updateItem(item)) return true;
        error = db.lastError(); return false;
    });
}

void PlaylistView::deleteCurrentPlaylist()
{
    if (m_reader == nullptr || m_currentPlaylistId <= 0) {
        return;
    }
    const Playlist playlist = m_playlists.value(m_currentPlaylistId);
    if (QMessageBox::question(this, QStringLiteral("Delete playlist"),
                              QStringLiteral("Delete \"%1\"?").arg(playlist.name))
        != QMessageBox::Yes) {
        return;
    }
    // Interrupt an in-flight drop-import first so the worker stops feeding items
    // into the row we're about to delete.
    if (m_importingPlaylists.contains(m_currentPlaylistId)) {
        emit stopPlaylistImportRequested(m_currentPlaylistId);
    }
    const qint64 playlistId = m_currentPlaylistId;
    if (usesCorePlaylists()) {
        writeCorePlaylist({UpdatePlaylist{playlist.coreId.toStdString(), {}, {}, true}});
        return;
    }
    writePlaylist([playlistId](PlaylistDatabase &db, QString &error) {
        if (db.deletePlaylist(playlistId)) return true;
        error = db.lastError(); return false;
    });
}

QList<QListWidgetItem *> PlaylistView::selectedEntryItems() const
{
    QList<QListWidgetItem *> entries = m_playlistList->selectedItems();
    entries.removeIf([](QListWidgetItem *item) {
        const QString kind = item->data(PlaylistKindRole).toString();
        return kind != QStringLiteral("playlist") && kind != QStringLiteral("queue");
    });
    std::sort(entries.begin(), entries.end(), [this](QListWidgetItem *a, QListWidgetItem *b) {
        return m_playlistList->row(a) < m_playlistList->row(b);
    });
    return entries;
}

QStringList PlaylistView::pathsForSelectorItems(const QList<QListWidgetItem *> &items) const
{
    QStringList paths;
    for (const QListWidgetItem *item : items) {
        const QString kind = item->data(PlaylistKindRole).toString();
        if (kind == QStringLiteral("queue")) {
            paths += pathsForSavedQueue(item->data(QueueSnapshotIdRole).toString(), nullptr);
        } else if (kind == QStringLiteral("playlist") && m_reader != nullptr) {
            for (const PlaylistItem &playlistItem : m_playlistItems.value(item->data(PlaylistIdRole).toLongLong())) {
                if (isPlayablePlaylistItem(playlistItem)) {
                    paths << playlistItem.trackPath;
                }
            }
        }
    }
    return paths;
}

void PlaylistView::deleteSelectedEntries()
{
    // Snapshot ids/keys/names up front: the deletions below rebuild the
    // selector (directly and via the saved-queue refresh), which destroys the
    // QListWidgetItems we are iterating.
    QVector<qint64> playlistIds;
    QStringList queueKeys;
    QStringList names;
    for (const QListWidgetItem *item : selectedEntryItems()) {
        if (item->data(PlaylistKindRole).toString() == QStringLiteral("queue")) {
            queueKeys << item->data(QueueSnapshotIdRole).toString();
        } else {
            playlistIds << item->data(PlaylistIdRole).toLongLong();
        }
        names << item->data(PlaylistNameRole).toString();
    }
    if (playlistIds.isEmpty() && queueKeys.isEmpty()) {
        return;
    }
    if (playlistIds.isEmpty() && queueKeys.size() == 1) {
        // Single saved queue: the owner shows its own richer confirmation.
        emit deleteSavedQueueRequested(queueKeys.first());
        return;
    }
    if (queueKeys.isEmpty() && playlistIds.size() == 1) {
        // Single playlist: keep the established one-name confirmation flow.
        m_currentPlaylistId = playlistIds.first();
        deleteCurrentPlaylist();
        return;
    }

    QStringList parts;
    if (!playlistIds.isEmpty()) {
        parts << (playlistIds.size() == 1
                      ? QStringLiteral("1 playlist")
                      : QStringLiteral("%1 playlists").arg(playlistIds.size()));
    }
    if (!queueKeys.isEmpty()) {
        parts << (queueKeys.size() == 1
                      ? QStringLiteral("1 saved queue")
                      : QStringLiteral("%1 saved queues").arg(queueKeys.size()));
    }
    QMessageBox box(this);
    box.setIcon(QMessageBox::Warning);
    box.setWindowTitle(QStringLiteral("Delete selection"));
    box.setText(QStringLiteral("Delete %1?").arg(parts.join(QStringLiteral(" and "))));
    box.setInformativeText(names.mid(0, 12).join(QStringLiteral("\n"))
                           + (names.size() > 12 ? QStringLiteral("\n…") : QString()));
    QPushButton *deleteButton = box.addButton(QStringLiteral("Delete"), QMessageBox::DestructiveRole);
    box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(QMessageBox::Cancel);
    box.exec();
    if (box.clickedButton() != deleteButton) {
        return;
    }

    if (m_reader != nullptr) {
        for (qint64 playlistId : playlistIds) {
            if (m_importingPlaylists.contains(playlistId)) {
                emit stopPlaylistImportRequested(playlistId);
            }

            if (playlistId == m_currentPlaylistId) {
                m_currentPlaylistId = 0;
            }
        }
    }
    if (usesCorePlaylists() && m_coreClient && !playlistIds.isEmpty() && !m_writePending) {
        QStringList ids;
        for (const auto &row : playlistIds) ids.push_back(corePlaylistId(row));
        m_writePending = m_coreWritePending = true;
        retireCorePlaylists(std::move(ids));
    } else if (!playlistIds.isEmpty()) writePlaylist([playlistIds](PlaylistDatabase &db, QString &error) {
        for (qint64 id : playlistIds) if (!db.deletePlaylist(id)) { error = db.lastError(); return false; }
        return true;
    });
    if (!queueKeys.isEmpty()) {
        // One signal for the whole batch: the owner deletes without another
        // prompt and refreshes the saved-queue entries (rebuilding this list).
        emit deleteSavedQueuesConfirmedRequested(queueKeys);
    }
    reloadPlaylists();
}

void PlaylistView::inspectPortableOrders()
{
    using namespace muzaiten::domain;
    const auto selected = m_coreClient ? m_coreClient->environment().selectedHistory : nullptr;
    const auto id = corePlaylistId(m_currentPlaylistId).toStdString();
    if (!selected || id.empty()) return;
    const auto proposals = portableOrderProposals(selected->corePath(), id);
    if (!proposals) {
        emit playlistNotice(QString::fromStdString(proposals.error().detail));
        return;
    }
    if (proposals->empty()) {
        emit playlistNotice(QStringLiteral("No imported order proposals"));
        return;
    }
    QStringList names;
    for (const auto &order : *proposals) {
        names.push_back(QStringLiteral("%1 · %2").arg(QString::fromStdString(order.digest),
            order.retired ? QStringLiteral("Retire playlist") : QStringLiteral("%1 occurrences").arg(order.occurrences)));
    }
    bool confirmed = false;
    const auto selectedOrder = QInputDialog::getItem(this, QStringLiteral("Imported orders"),
        QStringLiteral("Choose a proposal to inspect"), names, 0, false, &confirmed);
    if (!confirmed) return;
    const auto &proposal = proposals->at(names.indexOf(selectedOrder));
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Imported order"));
    dialog.resize(720, 380);
    auto *layout = new QVBoxLayout(&dialog);
    auto *list = new QListWidget(&dialog);
    layout->addWidget(list);
    auto *more = new QPushButton(QStringLiteral("Load next 128 occurrences"), &dialog);
    layout->addWidget(more);
    auto *close = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    connect(close, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(close);
    const auto load = [&, offset = std::size_t{0}]() mutable {
        const auto rows = portableProposalOrder(selected->corePath(), id, proposal.digest, offset);
        if (!rows) {
            emit playlistNotice(QString::fromStdString(rows.error().detail));
            dialog.reject();
            return;
        }
        list->clear();
        for (const auto &row : *rows) {
            const auto occurrence = muzaiten::musicdata::textMember(row.body, "id");
            const auto recording = muzaiten::musicdata::textMember(row.body, "recording");
            list->addItem(QStringLiteral("%1 · %2 · %3").arg(row.place + 1)
                .arg(QString::fromStdString(std::string(occurrence)), QString::fromStdString(std::string(recording))));
            offset = std::size_t(row.place) + 1;
        }
        more->setEnabled(offset < proposal.occurrences);
    };
    connect(more, &QPushButton::clicked, &dialog, load);
    more->click();
    dialog.exec();
}

void PlaylistView::inspectPortableMatches(const QString &recording)
{
    using namespace muzaiten::domain;
    const auto selected = m_coreClient ? m_coreClient->environment().selectedHistory : nullptr;
    if (!selected) return;
    AsyncUiWork::run(this, [selected, id = recording.toStdString()] {
        return portableMatches(selected->corePath(), id);
    }, [this](CoreResult<std::vector<PortableMatch>> options) {
        if (!options) {
            emit playlistNotice(QString::fromStdString(options.error().detail));
            return;
        }
        if (options->empty()) {
            emit playlistNotice(QStringLiteral("No qualified recording matches"));
            return;
        }
        QStringList labels;
        for (const auto &option : *options) {
            const auto &label = option.label.empty() ? option.basis : option.label;
            labels.push_back(option.withdraw ? QStringLiteral("Withdraw match with %1 (%2)")
                .arg(QString::fromStdString(option.other), QString::fromStdString(label))
                : QStringLiteral("Accept match with %1 (%2)")
                .arg(QString::fromStdString(option.other), QString::fromStdString(label)));
        }
        bool confirmed = false;
        const auto action = QInputDialog::getItem(this, QStringLiteral("Recording matches"),
            QStringLiteral("Recording identity action"), labels, 0, false, &confirmed);
        if (!confirmed) return;
        const auto match = options->at(labels.indexOf(action));
        m_coreClient->matchPortable(this, match, [this, withdrawn = match.withdraw](const QJsonObject &result) {
            const auto error = result.value(QStringLiteral("error")).toString();
            if (!error.isEmpty()) emit playlistNotice(error);
            else emit playlistNotice(withdrawn ? QStringLiteral("Recording match withdrawn") : QStringLiteral("Recording match accepted"));
        });
    });
}

void PlaylistView::importPortableData()
{
    if (!usesCorePlaylists() || !m_coreClient) return;
    const auto selected = QFileDialog::getOpenFileName(this, QStringLiteral("Import portable data"), {},
        QStringLiteral("Portable music data (*.mzt *.mhm *.mlb)"));
    if (!selected.isEmpty()) importPortableFile(selected);
}

void PlaylistView::importPortableFile(const QString &selected)
{
    using namespace muzaiten::domain;
    if (!usesCorePlaylists() || !m_coreClient) return;
    ImportPortable command{QFile::encodeName(selected).constData(), {}};
    if (selected.endsWith(QStringLiteral(".mlb"), Qt::CaseInsensitive)) {
        QDialog chain(this);
        chain.setWindowTitle(QStringLiteral("Bundle ancestry"));
        auto *layout = new QVBoxLayout(&chain);
        layout->addWidget(new QLabel(QStringLiteral("Add preceding segments in order, starting with the root."), &chain));
        auto *files = new QListWidget(&chain);
        files->setDragDropMode(QAbstractItemView::InternalMove);
        layout->addWidget(files);
        auto *add = new QPushButton(QStringLiteral("Add segment…"), &chain);
        connect(add, &QPushButton::clicked, &chain, [files, &chain] {
            files->addItems(QFileDialog::getOpenFileNames(&chain, QStringLiteral("Add preceding segments"), {},
                QStringLiteral("Library bundle (*.mlb)")));
        });
        layout->addWidget(add);
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &chain);
        connect(buttons, &QDialogButtonBox::accepted, &chain, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, &chain, &QDialog::reject);
        layout->addWidget(buttons);
        if (chain.exec() != QDialog::Accepted) return;
        for (int i = 0; i < files->count(); ++i)
            command.ancestors.emplace_back(QFile::encodeName(files->item(i)->text()).constData());
    }

    auto *progress = new QProgressDialog(QStringLiteral("Checking portable data…"), QStringLiteral("Cancel"), 0, 0, this);
    progress->setWindowModality(Qt::WindowModal);
    progress->setAttribute(Qt::WA_DeleteOnClose);
    auto cancel = std::make_shared<std::atomic_bool>(false);
    command.cancelled = cancel;
    connect(progress, &QProgressDialog::canceled, this, [cancel] { cancel->store(true); });
    connect(progress, &QObject::destroyed, this, [cancel] { cancel->store(true); });
    m_coreClient->importPortable(this, std::move(command), [this, progress = QPointer(progress)](const QJsonObject &result) {
        if (progress) progress->close();
        const auto error = result.value(QStringLiteral("error")).toString();
        if (!error.isEmpty()) {
            emit playlistNotice(error);
            return;
        }
        if (result.value(QStringLiteral("replayed")).toBool()) {
            emit playlistNotice(QStringLiteral("This portable document is already imported."));
            return;
        }
        emit playlistNotice(QStringLiteral("Imported %1 playlists, %2 order proposals, %3 listens")
            .arg(result.value(QStringLiteral("playlists")).toInteger())
            .arg(result.value(QStringLiteral("proposals")).toInteger())
            .arg(result.value(QStringLiteral("listens")).toInteger()));
    });
    progress->show();
}

void PlaylistView::exportPortableLibrary()
{
    exportPortableData(muzaiten::musicdata::Carrier::Mlb, {});
}

void PlaylistView::exportPortableHistory()
{
    using namespace muzaiten::domain;
    const auto selected = m_coreClient ? m_coreClient->environment().selectedHistory : nullptr;
    if (!selected) return;
    const auto snapshot = HistoryStore::open(*selected);
    const auto installation = snapshot ? snapshot->installation()
        : CoreResult<HistoryInstallation>(std::unexpected(snapshot.error()));
    const auto initial = installation ? QString::fromStdString(installation->listener) : QString{};
    const auto listener = QInputDialog::getText(this, QStringLiteral("Export listener history"), QStringLiteral("Listener ID"),
        QLineEdit::Normal, initial).trimmed();
    if (!listener.isEmpty()) exportPortableData(muzaiten::musicdata::Carrier::Mhm, listener);
}

void PlaylistView::exportPortableData(muzaiten::musicdata::Carrier carrier, const QString &selection)
{
    using enum muzaiten::musicdata::Carrier;
    if (!m_coreClient) return;
    const auto format = carrier == Mzt ? QStringLiteral("mzt") : carrier == Mhm ? QStringLiteral("mhm") : QStringLiteral("mlb");
    const auto choice = QMessageBox::question(this, QStringLiteral("Export portable data"),
        QStringLiteral("Export a sharing copy? Choose No to include the private fields."),
        QMessageBox::Yes | QMessageBox::No | QMessageBox::Cancel, QMessageBox::Yes);
    if (choice == QMessageBox::Cancel) return;
    const bool sharing = choice == QMessageBox::Yes;
    const auto file = QFileDialog::getSaveFileName(this, QStringLiteral("Export portable data"),
        QStringLiteral("library.%1").arg(format), QStringLiteral("Portable music data (*.%1)").arg(format),
        nullptr, QFileDialog::DontConfirmOverwrite);
    if (file.isEmpty()) return;
    m_coreClient->exportPortable(this, {carrier, QFile::encodeName(file).constData(), selection.toStdString(), {}, sharing},
        [this](const QJsonObject &result) {
            const auto error = result.value(QStringLiteral("error")).toString();
            emit playlistNotice(error.isEmpty() ? QStringLiteral("Portable file exported") : error);
        });
}

void PlaylistView::exportCurrentPlaylist()
{
    if (usesCorePlaylists() && !currentSelectionIsSavedQueue()) {
        const auto id = corePlaylistId(m_currentPlaylistId);
        if (!id.isEmpty()) exportPortableData(muzaiten::musicdata::Carrier::Mzt, id);
        return;
    }
    if (m_reader == nullptr || m_currentPlaylistId <= 0) {
        return;
    }
    const Playlist playlist = m_playlists.value(m_currentPlaylistId);
    const QVector<PlaylistItem> items = m_playlistItems.value(m_currentPlaylistId);

    QString selectedFilter;
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("Export playlist"),
        QStringLiteral("%1.m3u8").arg(playlist.name),
        QStringLiteral("M3U8 playlist (*.m3u8);;CSV (*.csv)"), &selectedFilter);
    if (path.isEmpty()) {
        return;
    }

    const bool csv = path.endsWith(QStringLiteral(".csv"), Qt::CaseInsensitive)
        || selectedFilter.contains(QStringLiteral("csv"), Qt::CaseInsensitive);
    AsyncUiWork::run(this, [path, items, csv]() -> QString {
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        return file.errorString();
    }
    QTextStream out(&file);

    if (csv) {
        const auto field = [](const QString &value) {
            QString escaped = value;
            escaped.replace(QLatin1Char('"'), QStringLiteral("\"\""));
            return QStringLiteral("\"%1\"").arg(escaped);
        };
        out << "ordinal,title,artist,album,duration_ms,path,status,query,comment,external_id,source_text\n";
        for (const PlaylistItem &item : items) {
            out << item.ordinal + 1 << ','
                << field(item.titleSnapshot) << ',' << field(item.artistSnapshot) << ','
                << field(item.albumSnapshot) << ',' << item.durationMs << ','
                << field(item.trackPath) << ',' << field(statusLabel(item.status)) << ','
                << field(item.query) << ',' << field(item.comment) << ','
                << field(item.externalId) << ',' << field(item.sourceText) << '\n';
        }
    } else {
        out << "#EXTM3U\n";
        for (const PlaylistItem &item : items) {
            if (!isPlayablePlaylistItem(item)) {
                continue;  // unresolved (pending/missing) rows have no playable path
            }
            const int seconds = static_cast<int>(item.durationMs / 1000);
            out << "#EXTINF:" << seconds << ',' << item.artistSnapshot << " - "
                << item.titleSnapshot << '\n' << item.trackPath << '\n';
        }
    }
        out.flush();
        return file.error() == QFile::NoError ? QString() : file.errorString();
    }, [this](QString error) {
        if (!error.isEmpty()) QMessageBox::warning(this, QStringLiteral("Export playlist"), error);
    });
}

void PlaylistView::removeSelectedItems()
{
    removeSelectedItemsImpl(/*missingOnly=*/false);
}

void PlaylistView::removeSelectedMissingItems()
{
    removeSelectedItemsImpl(/*missingOnly=*/true);
}

void PlaylistView::removeSelectedItemsImpl(bool missingOnly)
{
    if (m_reader == nullptr || m_currentPlaylistId <= 0 || m_itemTable->selectionModel() == nullptr) {
        return;
    }
    QVector<int> rows;
    for (const QModelIndex &index : m_itemTable->selectionModel()->selectedRows(0)) {
        rows.push_back(index.row());
    }
    if (rows.isEmpty() && currentItemRow() >= 0) {
        rows.push_back(currentItemRow());
    }
    // Resolve to item ids up front (display rows may be sorted), then delete by
    // descending ordinal so the per-removal ordinal compaction stays valid.
    // When missingOnly, keep just the broken rows so a rough range-select drops
    // only the missing entries and leaves the playable ones in place.
    QVector<PlaylistItem> targets;
    for (int row : rows) {
        if (const PlaylistItem *item = itemForDisplayRow(row)) {
            if (missingOnly && item->status != PlaylistItemStatus::Missing) {
                continue;
            }
            targets.push_back(*item);
        }
    }
    if (targets.isEmpty()) {
        return;
    }
    std::sort(targets.begin(), targets.end(),
              [](const PlaylistItem &a, const PlaylistItem &b) { return a.ordinal > b.ordinal; });
    if (usesCorePlaylists()) {
        std::vector<std::string> occurrences;
        for (const auto &item : targets) occurrences.push_back(item.occurrenceId.toStdString());
        writeCorePlaylist({RemovePlaylistOccurrences{corePlaylistId(m_currentPlaylistId).toStdString(), std::move(occurrences)}});
        return;
    }
    pushUndoSnapshot();
    const qint64 playlistId = m_currentPlaylistId;
    writePlaylist([targets](PlaylistDatabase &db, QString &error) {
        for (const PlaylistItem &item : targets) if (!db.removeItem(item.id)) { error = db.lastError(); return false; }
        return true;
    }, [this, playlistId] { emit playlistItemsChanged(playlistId); });
}

// NOTE: the Keybinds-dialog reference for this view lives in
// ui/ViewKeyReferences.cpp — update it when changing keys here.
bool PlaylistView::eventFilter(QObject *watched, QEvent *event)
{
    const bool playlistListWatched = m_playlistList != nullptr
        && (watched == m_playlistList || watched == m_playlistList->viewport());
    const bool itemTableWatched = m_itemTable != nullptr
        && (watched == m_itemTable || watched == m_itemTable->viewport());
    if ((watched == m_playlistList || watched == m_itemTable) && event->type() == QEvent::FocusIn) {
        updatePaneFocus();
        return QWidget::eventFilter(watched, event);
    }
    if ((watched == m_playlistList || watched == m_itemTable) && event->type() == QEvent::FocusOut) {
        updatePaneFocus();
        return QWidget::eventFilter(watched, event);
    }
    if (itemTableWatched && event->type() == QEvent::MouseMove) {
        auto *mouse = static_cast<QMouseEvent *>(event);
        const QModelIndex index = m_itemTable->indexAt(mouse->pos());
        setHoveredItemRow(index.isValid() ? index.row() : -1);
        const QModelIndex ratingIndex = index.isValid() && index.column() == RatingColumn ? index : QModelIndex();
        if (m_hoverRatingIndex.isValid() && m_hoverRatingIndex != ratingIndex) {
            m_itemModel->setData(m_hoverRatingIndex, StarRating::unset, HoverRatingRole);
        }
        m_hoverRatingIndex = ratingIndex;
        return QWidget::eventFilter(watched, event);
    }
    if (itemTableWatched && event->type() == QEvent::Leave) {
        setHoveredItemRow(-1);
        if (m_hoverRatingIndex.isValid()) {
            m_itemModel->setData(m_hoverRatingIndex, StarRating::unset, HoverRatingRole);
            m_hoverRatingIndex = QModelIndex();
        }
        return QWidget::eventFilter(watched, event);
    }
    if (event->type() == QEvent::Wheel) {
        auto *wheel = static_cast<QWheelEvent *>(event);
        if (playlistListWatched
            && ui::applyCtrlWheelRowHeight(wheel, m_playlistRowHeight, 18, 48, [this](int h) {
                   m_playlistRowHeight = h;
                   applyPlaylistRowHeights();
                   emit viewSettingsChanged();
               })) {
            return true;
        }
        if (itemTableWatched
            && ui::applyCtrlWheelRowHeight(wheel, m_itemTable->verticalHeader()->defaultSectionSize(), 18, 48,
                   [this](int h) {
                       m_itemTable->verticalHeader()->setDefaultSectionSize(h);
                       emit viewSettingsChanged();
                   })) {
            return true;
        }
    }
    if (playlistListWatched && event->type() == QEvent::Resize) {
        updateSavedQueueSpacerHeight();
        updateHeader();  // elision depends on the sidebar width
        return QWidget::eventFilter(watched, event);
    }
    // Clicking a saved-queue group header folds/unfolds the group.
    if (playlistListWatched && event->type() == QEvent::MouseButtonPress) {
        auto *mouse = static_cast<QMouseEvent *>(event);
        if (mouse->button() == Qt::LeftButton) {
            const QListWidgetItem *item = m_playlistList->itemAt(mouse->position().toPoint());
            if (item != nullptr && item->data(PlaylistSeparatorRole).toBool()
                && !item->data(PlaylistGroupRole).toString().isEmpty()) {
                toggleQueueGroupFold(item->data(PlaylistGroupRole).toString());
                return true;
            }
        }
    }
    if (event->type() != QEvent::KeyPress) {
        return QWidget::eventFilter(watched, event);
    }
    auto *ke = static_cast<QKeyEvent *>(event);
    const int key = ke->key();
    const Qt::KeyboardModifiers mods = ke->modifiers();

    // Esc / C-g interrupts a running background drop-import (and only then, so it
    // doesn't swallow Escape the rest of the time).
    if ((key == Qt::Key_Escape || (mods == Qt::ControlModifier && key == Qt::Key_G))
        && !m_importingPlaylists.isEmpty()) {
        emit importInterruptRequested();
        return true;
    }

    if (watched == m_playlistList) {
        if (mods == Qt::ControlModifier && key == Qt::Key_D) {
            deleteSelectedEntries();
            return true;
        }
        if ((mods == Qt::NoModifier && key == Qt::Key_U)
            || (mods == Qt::ControlModifier && (key == Qt::Key_Z || key == Qt::Key_Slash))) {
            undoLastChange();
            return true;
        }
        if ((mods == Qt::ControlModifier && key == Qt::Key_R)
            || (mods == (Qt::ControlModifier | Qt::ShiftModifier) && key == Qt::Key_Z)) {
            redoLastChange();
            return true;
        }
        // Shift+j/k extend the selection like the platform Shift+Down/Up
        // (translated so Qt's own anchored range selection does the work).
        if (mods == Qt::ShiftModifier
            && (key == Qt::Key_J || key == Qt::Key_N || key == Qt::Key_K || key == Qt::Key_P)) {
            QKeyEvent arrow(QEvent::KeyPress,
                            key == Qt::Key_J || key == Qt::Key_N ? Qt::Key_Down : Qt::Key_Up,
                            Qt::ShiftModifier);
            QCoreApplication::sendEvent(m_playlistList, &arrow);
            return true;
        }
        switch (key) {
        case Qt::Key_Z: {
            // Fold/unfold the saved-queue group under the cursor.
            const QListWidgetItem *current = m_playlistList->currentItem();
            if (current != nullptr) {
                toggleQueueGroupFold(current->data(PlaylistGroupRole).toString());
            }
            return true;
        }
        case Qt::Key_J:
        case Qt::Key_N:
            m_playlistList->setCurrentRow(nextSelectablePlaylistRow(
                m_playlistList, std::min(m_playlistList->count() - 1, m_playlistList->currentRow() + 1), +1));
            return true;
        case Qt::Key_K:
        case Qt::Key_P:
            m_playlistList->setCurrentRow(nextSelectablePlaylistRow(
                m_playlistList, std::max(0, m_playlistList->currentRow() - 1), -1));
            return true;
        case Qt::Key_L:
        case Qt::Key_Right:
            if (m_currentPlaylistId > 0 || currentSelectionIsSavedQueue()) {
                m_itemTable->setFocus(Qt::OtherFocusReason);
                if (currentItemRow() < 0 && m_itemModel->rowCount() > 0) {
                    setCurrentItemRow(0);
                }
            }
            return true;
        case Qt::Key_Return:
        case Qt::Key_Enter:
            playCurrentPlaylist();
            return true;
        case Qt::Key_Space:
            addCurrentPlaylistToQueue();
            return true;
        case Qt::Key_Equal:
        case Qt::Key_Plus:
            addSongToCurrentPlaylist();
            return true;
        case Qt::Key_Insert:
        case Qt::Key_A:
            createPlaylist();
            return true;
        case Qt::Key_T:
            m_selectorMetadata = m_selectorMetadata == SelectorMetadata::None
                ? SelectorMetadata::CreatedAt
                : SelectorMetadata::None;
            reloadPlaylists();
            emit viewSettingsChanged();
            return true;
        case Qt::Key_R:
        case Qt::Key_F2:
            renameCurrentPlaylist();
            return true;
        case Qt::Key_C:
            editCurrentPlaylistComment();
            return true;
        case Qt::Key_Delete:
            deleteSelectedEntries();
            return true;
        case Qt::Key_X:
            exportCurrentPlaylist();
            return true;
        case Qt::Key_I:
            if (usesCorePlaylists()) importPortableData();
            else importIntoCurrentPlaylist();
            return true;
        default:
            break;
        }
        return QWidget::eventFilter(watched, event);
    }

    if (watched == m_itemTable) {
        // "/" search over the tracklist, mirroring the main view: open, M-n/M-p
        // cycle confirmed matches, Esc clears the constraint.
        if (m_search != nullptr) {
            if (mods == Qt::NoModifier && key == Qt::Key_Slash) {
                m_search->open();
                return true;
            }
            if (mods == Qt::AltModifier && key == Qt::Key_N) {
                m_search->cycle(+1);
                return true;
            }
            if (mods == Qt::AltModifier && key == Qt::Key_P) {
                m_search->cycle(-1);
                return true;
            }
            if (key == Qt::Key_Escape && (m_search->isSearchVisible() || m_search->hasActiveQuery())) {
                m_search->escape();
                return true;
            }
        }
        // Shift+n/p (and the hjkl-equivalent Shift+j/k) reorder the selection.
        // Arrow variants are intentionally omitted — Shift+Arrow is the platform
        // selection-extend gesture and rebinding it would surprise.
        if (mods == Qt::ShiftModifier && (key == Qt::Key_N || key == Qt::Key_J)) {
            moveSelectedItems(+1);
            return true;
        }
        if (mods == Qt::ShiftModifier && (key == Qt::Key_P || key == Qt::Key_K)) {
            moveSelectedItems(-1);
            return true;
        }
        if (key == Qt::Key_Less && (mods == Qt::NoModifier || mods == Qt::ShiftModifier)) {
            moveSelectedItemsToTop();
            return true;
        }
        if (key == Qt::Key_Greater && (mods == Qt::NoModifier || mods == Qt::ShiftModifier)) {
            moveSelectedItemsToBottom();
            return true;
        }
        if (mods == Qt::ControlModifier && key == Qt::Key_W) {
            cutSelectedItems();
            return true;
        }
        if (mods == Qt::AltModifier && key == Qt::Key_W) {
            copySelectedItems();
            return true;
        }
        if ((mods == Qt::NoModifier && key == Qt::Key_Y)
            || (mods == (Qt::ControlModifier | Qt::ShiftModifier) && key == Qt::Key_V)) {
            pasteItems();
            return true;
        }
        if (mods == Qt::ShiftModifier && key == Qt::Key_D) {
            deduplicateCurrentPlaylist();
            return true;
        }
        if (mods == Qt::ControlModifier && key == Qt::Key_D) {
            removeSelectedItems();
            return true;
        }
        if ((mods == Qt::NoModifier && key == Qt::Key_U)
            || (mods == Qt::ControlModifier && (key == Qt::Key_Z || key == Qt::Key_Slash))) {
            undoLastChange();
            return true;
        }
        if ((mods == Qt::ControlModifier && key == Qt::Key_R)
            || (mods == (Qt::ControlModifier | Qt::ShiftModifier) && key == Qt::Key_Z)) {
            redoLastChange();
            return true;
        }
        switch (key) {
        case Qt::Key_J:
        case Qt::Key_N:
            setCurrentItemRow(std::min(m_itemModel->rowCount() - 1, currentItemRow() + 1), +1);
            return true;
        case Qt::Key_K:
        case Qt::Key_P:
            setCurrentItemRow(std::max(0, currentItemRow() - 1), -1);
            return true;
        case Qt::Key_H:
        case Qt::Key_Left:
            focusPlaylistList();
            return true;
        case Qt::Key_Return:
        case Qt::Key_Enter: {
            playCurrentItem();
            return true;
        }
        case Qt::Key_Space: {
            addSelectedItemsToQueue();
            return true;
        }
        case Qt::Key_Equal:  // = and + (shift+=) both open the add-song modal
        case Qt::Key_Plus:
            addSongToCurrentPlaylist();
            return true;
        case Qt::Key_A: {
            addSelectedItemsToPlaylist();
            return true;
        }
        case Qt::Key_E: {
            editCurrentItem();
            return true;
        }
        case Qt::Key_C:
            editCurrentItemComment();
            return true;
        case Qt::Key_Delete:
            removeSelectedItems();
            return true;
        case Qt::Key_S:
            if (mods == Qt::NoModifier) {
                cycleAddedSort();
                return true;
            }
            break;
        case Qt::Key_I:
            if (mods == Qt::NoModifier) {
                const PlaylistItem *item = itemForDisplayRow(currentItemRow());
                if (item != nullptr && isPlayablePlaylistItem(*item)) {
                    emit propertiesForPathRequested(item->trackPath);
                }
                return true;
            }
            break;
        default:
            break;
        }
        return QWidget::eventFilter(watched, event);
    }

    return QWidget::eventFilter(watched, event);
}

void PlaylistView::refreshTheme()
{
    if (m_refreshingTheme) {
        return;
    }
    m_refreshingTheme = true;
    const auto repolish = [](QWidget *w) {
        if (w == nullptr) return;
        if (w->style() != nullptr) {
            w->style()->unpolish(w);
            w->style()->polish(w);
        }
        w->update();
    };
    restylePanelBorders(true);
    repolish(this);
    repolish(m_header);
    repolish(m_splitter);
    repolish(m_playlistList);
    if (m_playlistList != nullptr) {
        repolish(m_playlistList->viewport());
    }
    repolish(m_search);
    repolish(m_dropHint);
    if (m_itemTable != nullptr) {
        m_itemTable->refreshTheme();
        applyHeaderViewStyle(m_itemTable->horizontalHeader(), kTableHeaderStyle, true);
        m_itemTable->viewport()->update();
        m_itemTable->horizontalHeader()->viewport()->update();
    }
    m_refreshingTheme = false;
}

void PlaylistView::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (!m_refreshingTheme
        && (event->type() == QEvent::PaletteChange
            || event->type() == QEvent::ApplicationPaletteChange
            || event->type() == QEvent::StyleChange
            || event->type() == QEvent::ThemeChange)) {
        refreshTheme();
        QTimer::singleShot(0, this, [this]() {
            refreshTheme();
        });
    }
}

namespace {

struct PlaylistDrop {
    QStringList paths;
    QString refusal;
};

PlaylistDrop playlistDrop(const QMimeData *mime, bool portable)
{
    if (!mime || !mime->hasUrls()) return {};

    // Foreign suffixes recognized by the legacy file importer.
    static const QStringList foreignSuffixes = {QStringLiteral("jsonl"), QStringLiteral("ndjson"),
        QStringLiteral("json"), QStringLiteral("m3u"), QStringLiteral("m3u8"),
        QStringLiteral("csv"), QStringLiteral("txt")};
    static const QStringList portableSuffixes = {QStringLiteral("mzt"), QStringLiteral("mhm"), QStringLiteral("mlb")};
    const auto urls = mime->urls();
    QStringList paths;
    for (const auto &url : urls) {
        const auto local = url.toLocalFile();
        const auto suffix = QFileInfo(local).suffix().toLower();
        if (portable && (!url.isLocalFile() || foreignSuffixes.contains(suffix))) {
            return {{}, QStringLiteral("Use Mahaf to convert foreign playlists to MZT, then import the MZT file here.")};
        }
        if ((portable ? portableSuffixes : foreignSuffixes).contains(suffix)) paths << local;
    }
    if (portable && !paths.isEmpty() && urls.size() != 1) {
        return {{}, QStringLiteral("Drop one portable file at a time (MZT, MHM or MLB).")};
    }
    return {std::move(paths), {}};
}

bool acceptPlaylistDrop(QDropEvent &event, const PlaylistDrop &drop)
{
    if (drop.paths.isEmpty() || !(event.possibleActions() & Qt::CopyAction)) {
        event.ignore();
        return false;
    }
    event.setDropAction(Qt::CopyAction);
    event.accept();
    return true;
}

} // namespace

void PlaylistView::dragEnterEvent(QDragEnterEvent *event)
{
    const bool portable = usesCorePlaylists();
    const auto drop = playlistDrop(event->mimeData(), portable);
    if (!drop.refusal.isEmpty()) {
        m_dropRefusal = drop.refusal;
        emit playlistNotice(m_dropRefusal);
    }
    if (!acceptPlaylistDrop(*event, drop)) return;

    if (!m_dropRefusal.isEmpty()) {
        emit clearPlaylistNoticeRequested(std::exchange(m_dropRefusal, {}));
    }
    m_dropHint->setText(portable ? QStringLiteral("Drop to import portable data")
                                : QStringLiteral("Drop to import as new playlists"));
    m_dropHint->setGeometry(rect().adjusted(6, 6, -6, -6));
    m_dropHint->raise();
    m_dropHint->show();
}

void PlaylistView::dragMoveEvent(QDragMoveEvent *event)
{
    if (!acceptPlaylistDrop(*event, playlistDrop(event->mimeData(), usesCorePlaylists())))
        m_dropHint->hide();
}

void PlaylistView::dragLeaveEvent(QDragLeaveEvent *event)
{
    Q_UNUSED(event);
    m_dropHint->hide();
}

void PlaylistView::dropEvent(QDropEvent *event)
{
    m_dropHint->hide();
    const bool portable = usesCorePlaylists();
    const auto drop = playlistDrop(event->mimeData(), portable);
    if (!acceptPlaylistDrop(*event, drop)) return;

    if (portable) {
        QTimer::singleShot(0, this, [this, file = drop.paths.front()] { importPortableFile(file); });
    } else {
        emit playlistFilesDropped(drop.paths);
    }
}

void PlaylistView::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    if (m_dropHint != nullptr && m_dropHint->isVisible()) {
        m_dropHint->setGeometry(rect().adjusted(6, 6, -6, -6));
    }
}

void PlaylistView::restylePanelBorders(bool force)
{
    if (m_splitter != nullptr) {
        applyPanelBorderStyleSheet(m_splitter,
                                   QStringLiteral("QSplitter#PlaylistFrame"),
                                   panelAllBorders(),
                                   {},
                                   force);
    }
    if (m_playlistList != nullptr) {
        applyPanelBorderStyleSheet(m_playlistList,
                                   QStringLiteral("QListWidget#PlaylistList"),
                                   panelRightBorder(),
                                   QStringLiteral(" background: palette(base);"),
                                   force);
    }
    if (m_itemTable != nullptr) {
        m_itemTable->setPanelBorders(panelNoBorders());
    }
}

void PlaylistView::reloadPlaylists()
{
    if (!m_reader) return;
    if (!m_selectorContext) m_selectorContext = new QObject(this);
    using Snapshot = LibraryReader::PlaylistSnapshot;
    const quint64 revision = ++m_selectorRevision;
    m_selectorLoading = true;
    m_header->setToolTip(QStringLiteral("Loading playlists"));
    auto loaded = [this, revision](Async::Result<Snapshot> result) {
        if (revision != m_selectorRevision) return;
        m_selectorLoading = false;
        if (!result.ok()) {
            if (result.status == Async::Status::Failed) {
                Async::Error err = result.error;
                if (err.operation.isEmpty()) err.operation = QStringLiteral("playlists");
                if (err.message.isEmpty()) err.message = QStringLiteral("Failed to load playlists");
                Async::recordDiagnostic(QStringLiteral("playlists"), err);
                const bool hasConfirmed = m_playlistsLoaded && !m_playlistOrder.isEmpty();
                setLoadError(err, hasConfirmed, FailedScope::Playlists);
                emit playlistNotice(Async::formatErrorSummary(err));
            } else {
                m_header->setToolTip(m_loadError);
            }
            m_writePending = m_coreWritePending;
            m_itemTable->setEnabled(true);
            m_playlistList->setEnabled(true);
            m_afterSelectorReload = {};
            m_afterItemsPlaylistId = 0;
            m_afterItemsReload = {};
            return;
        }
        m_playlistsLoaded = true;
        clearLoadError();
        ++m_itemsRevision;
        m_reader->supersede(this, m_itemsRevision);
        m_playlistOrder = result.value->playlists;
        m_playlists.clear();
        for (const Playlist &playlist : m_playlistOrder) m_playlists.insert(playlist.id, playlist);
        if (usesCorePlaylists()) {
            m_undoStack.removeIf([this](const auto &entry) { return !m_playlists.contains(entry.playlistId); });
            m_playlistItems.removeIf([this](const auto &it) { return !m_playlists.contains(it.key()); });
            if (m_playlistItems.isEmpty()) m_trackCache.clear();
            m_coreItemsStale = true;
            if (m_afterItemsPlaylistId != 0 && !m_playlists.contains(m_afterItemsPlaylistId)) {
                m_afterItemsPlaylistId = 0;
                m_afterItemsReload = {};
            }
        } else {
            m_playlistItems = std::move(result.value->items);
            m_trackCache = std::move(result.value->tracks);
        }
        populatePlaylists();
        m_writePending = m_coreWritePending;
        m_itemTable->setEnabled(true);
        m_playlistList->setEnabled(true);
        auto done = std::move(m_afterSelectorReload);
        m_afterSelectorReload = {};
        const quint64 itemsRevBeforeDone = m_itemsRevision;
        if (done) done();
        if (revision == m_selectorRevision && usesCorePlaylists()) {
            if (m_currentPlaylistId > 0 && m_currentQueueSnapshotId.isEmpty()) {
                if (m_itemsRevision == itemsRevBeforeDone) {
                    reloadItems();
                }
            } else {
                m_playlistItems.clear();
                m_trackCache.clear();
                m_coreItemsStale = false;
                m_afterItemsPlaylistId = 0;
                m_afterItemsReload = {};
            }
        }
    };
    if (usesCorePlaylists()) {
        m_reader->corePlaylists(m_selectorContext, revision, {}, /*includeItems=*/false, std::move(loaded));
        return;
    }
    m_reader->read(m_selectorContext, revision, [](LibraryReader::Stores &stores) {
        Snapshot snapshot;
        snapshot.playlists = stores.playlists.playlists();
        QVector<qint64> ids;
        for (const Playlist &playlist : snapshot.playlists) ids.push_back(playlist.id);
        snapshot.items = stores.playlists.itemsForPlaylists(ids);
        QStringList paths;
        for (const auto &items : snapshot.items) for (const PlaylistItem &item : items)
            if (!item.trackPath.isEmpty()) paths.push_back(item.trackPath);
        paths.removeDuplicates();
        for (const Track &track : stores.library.tracksForPaths(paths)) snapshot.tracks.insert(track.path, track);
        return snapshot;
    }, std::move(loaded));
}

void PlaylistView::reloadItems()
{
    if (!m_reader || m_currentPlaylistId <= 0 || !m_currentQueueSnapshotId.isEmpty()) {
        ++m_itemsRevision;
        if (m_reader) m_reader->supersede(this, m_itemsRevision);
        m_afterItemsPlaylistId = 0;
        m_afterItemsReload = {};
        if (usesCorePlaylists()) {
            m_playlistItems.clear();
            m_trackCache.clear();
            m_coreItemsStale = false;
        }
        if (!m_currentQueueSnapshotId.isEmpty()) {
            clearLoadError();
        }
        showCachedItems();
        return;
    }
    const qint64 id = m_currentPlaylistId;
    if (m_afterItemsPlaylistId != 0 && m_afterItemsPlaylistId != id) {
        m_afterItemsPlaylistId = 0;
        m_afterItemsReload = {};
    }
    const quint64 revision = ++m_itemsRevision;
    if (usesCorePlaylists()) {
        const QString coreId = corePlaylistId(id);
        if (coreId.isEmpty()) {
            m_reader->supersede(this, revision);
            m_playlistItems.clear();
            m_trackCache.clear();
            m_coreItemsStale = false;
            m_afterItemsPlaylistId = 0;
            m_afterItemsReload = {};
            showCachedItems();
            return;
        }
        if (!m_playlistItems.contains(id) || m_loadedTracklistStateKey != tracklistViewStateKey()) {
            showCachedItems();
        }
        m_reader->corePlaylists(this, revision, coreId, /*includeItems=*/true,
            [this, id, revision](Async::Result<LibraryReader::PlaylistSnapshot> result) {
                if (revision != m_itemsRevision || id != m_currentPlaylistId || !m_currentQueueSnapshotId.isEmpty()) {
                    return;
                }
                if (!result.ok()) {
                    if (result.status == Async::Status::Failed) {
                        Async::Error err = result.error;
                        if (err.operation.isEmpty()) err.operation = QStringLiteral("playlist_items");
                        if (err.message.isEmpty()) err.message = QStringLiteral("Failed to load playlist items");
                        Async::recordDiagnostic(QStringLiteral("playlists"), err);
                        const bool hasConfirmed = m_playlistItems.contains(id) && !m_playlistItems.value(id).isEmpty();
                        setLoadError(err, hasConfirmed, FailedScope::Items);
                        if (!hasConfirmed) {
                            m_playlistItems.remove(id);
                            m_trackCache.clear();
                            m_coreItemsStale = false;
                            showCachedItems();
                        }
                        emit playlistNotice(Async::formatErrorSummary(err));
                    }
                    m_afterItemsPlaylistId = 0;
                    m_afterItemsReload = {};
                    return;
                }
                clearLoadError();
                m_playlistItems.clear();
                QVector<PlaylistItem> items;
                if (!result.value->playlists.isEmpty()) {
                    const Playlist &updated = result.value->playlists.front();
                    items = result.value->items.take(updated.id);
                } else {
                    items = result.value->items.take(id);
                }
                const int count = static_cast<int>(items.size());
                if (m_playlists.contains(id)) {
                    m_playlists[id].itemCount = count;
                    for (int row = 0; row < m_playlistList->count(); ++row) {
                        if (m_playlistList->item(row)->data(PlaylistIdRole).toLongLong() == id) {
                            m_playlistList->item(row)->setData(PlaylistItemCountRole, count);
                            break;
                        }
                    }
                }
                m_playlistItems.insert(id, std::move(items));
                m_trackCache = std::move(result.value->tracks);
                m_coreItemsStale = false;
                showCachedItems();
                if (m_afterItemsPlaylistId == id) {
                    auto after = std::move(m_afterItemsReload);
                    m_afterItemsReload = {};
                    m_afterItemsPlaylistId = 0;
                    if (after) after();
                }
            });
        return;
    }
    // The selector snapshot holds every playlist's items, so the target's rows
    // are already available while this refresh reads them again.
    showCachedItems();
    struct ItemsSnapshot { QVector<PlaylistItem> items; QVector<Track> tracks; };
    m_reader->read(this, revision, [id](LibraryReader::Stores &stores) {
        ItemsSnapshot snapshot;
        snapshot.items = stores.playlists.items(id);
        QStringList paths;
        for (const PlaylistItem &item : snapshot.items) if (!item.trackPath.isEmpty()) paths.push_back(item.trackPath);
        snapshot.tracks = stores.library.tracksForPaths(paths);
        return snapshot;
    }, [this, id, revision](Async::Result<ItemsSnapshot> result) {
        if (revision != m_itemsRevision || id != m_currentPlaylistId || !m_currentQueueSnapshotId.isEmpty()) return;
        if (!result.ok()) {
            if (result.status == Async::Status::Failed) {
                Async::Error err = result.error;
                if (err.operation.isEmpty()) err.operation = QStringLiteral("playlist_items");
                if (err.message.isEmpty()) err.message = QStringLiteral("Failed to load playlist items");
                Async::recordDiagnostic(QStringLiteral("playlists"), err);
                const bool hasConfirmed = m_playlistItems.contains(id) && !m_playlistItems.value(id).isEmpty();
                setLoadError(err, hasConfirmed, FailedScope::Items);
                emit playlistNotice(Async::formatErrorSummary(err));
            }
            return;
        }
        clearLoadError();
        m_playlistItems.insert(id, std::move(result.value->items));
        for (const Track &track : result.value->tracks) m_trackCache.insert(track.path, track);
        showCachedItems();
    });
}

void PlaylistView::retireCorePlaylists(QStringList remaining)
{
    if (remaining.isEmpty()) {
        m_coreWritePending = false;
        reloadPlaylists();
        return;
    }
    const auto id = remaining.takeFirst().toStdString();
    m_coreClient->submitPlaylist(this, {UpdatePlaylist{id, {}, {}, true}},
        [this, remaining = std::move(remaining)](QString, QStringList, QString error) mutable {
            if (!error.isEmpty()) emit playlistNotice(error);
            retireCorePlaylists(std::move(remaining));
        });
}

void PlaylistView::writeCorePlaylist(PlaylistCommand command, std::function<void(QString)> done)
{
    if (!m_coreClient || m_writePending) return;
    const bool structural = std::holds_alternative<ReorderPlaylistOccurrences>(command.body)
        || std::holds_alternative<RemovePlaylistOccurrences>(command.body)
        || std::holds_alternative<AppendPlaylistOccurrences>(command.body);
    const UndoSnapshot before{m_currentPlaylistId, m_items};
    m_writePending = true;
    m_coreWritePending = true;
    m_coreClient->submitPlaylist(this, std::move(command),
        [this, structural, before, done = std::move(done)](QString playlist, QStringList, QString error) {
            m_coreWritePending = false;
            if (!error.isEmpty()) {
                m_writePending = false;
                emit playlistNotice(error);
                return;
            }
            if (structural) {
                m_undoStack.push_back(before);
                if (m_undoStack.size() > 50) m_undoStack.removeFirst();
                m_redoStack.clear();
            }
            if (done) done(playlist);
            reloadPlaylists();
        });
}

void PlaylistView::writePlaylist(std::function<bool(PlaylistDatabase &, QString &)> work,
                                std::function<void()> done)
{
    if (usesCorePlaylists() || !m_writer || m_writePending) return;
    m_writePending = true;
    // Disabling the focused pane hands focus to the next widget in the chain.
    // Remember which pane held it so the completed write hands it back.
    QWidget *const focus = QApplication::focusWidget();
    QPointer<QWidget> refocus;
    if (focus == m_itemTable || m_itemTable->isAncestorOf(focus)) refocus = m_itemTable;
    else if (focus == m_playlistList || m_playlistList->isAncestorOf(focus)) refocus = m_playlistList;
    const auto finish = [this, refocus] {
        m_itemTable->setEnabled(true);
        m_playlistList->setEnabled(true);
        if (refocus != nullptr && !refocus->hasFocus()) refocus->setFocus(Qt::OtherFocusReason);
    };
    m_itemTable->setEnabled(false);
    m_playlistList->setEnabled(false);
    m_writer->write(this, 0, LibraryWriter::Store::Playlists, [work = std::move(work)](LibraryWriter::Stores &stores, QString &error) {
        return work(stores.playlists, error);
    }, [this, done = std::move(done), finish](Async::Result<bool> result) {
        finish();
        if (!result.ok()) {
            m_writePending = false;
            QMessageBox::warning(this, QStringLiteral("Playlist"), result.error.message);
            return;
        }
        m_afterSelectorReload = std::move(done);
        reloadPlaylists();
    });
}

void PlaylistView::appendImportedItems(qint64 playlistId, const QVector<PlaylistItem> &items)
{
    auto &cached = m_playlistItems[playlistId];
    QSet<qint64> ids;
    for (const auto &item : cached) ids.insert(item.id);
    for (const auto &item : items) if (!ids.contains(item.id)) { cached.push_back(item); ids.insert(item.id); }
    if (m_playlists.contains(playlistId)) m_playlists[playlistId].itemCount = static_cast<int>(cached.size());
    if (m_currentPlaylistId == playlistId && m_currentQueueSnapshotId.isEmpty()) showCachedItems();
    refreshImportingPlaylist(playlistId);
}

void PlaylistView::setImportingPlaylists(const QSet<qint64> &ids)
{
    const auto previous = m_importingPlaylists;
    for (qint64 id : previous) if (!ids.contains(id)) setPlaylistImporting(id, false);
    for (qint64 id : ids) setPlaylistImporting(id, true);
}
