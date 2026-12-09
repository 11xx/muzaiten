#include "ui/QueueTable.h"
#include "ui/ReadFailureBanner.h"

#include "core/HumanQuantity.h"
#include "core/MediaRef.h"
#include "core/TrackDisplay.h"
#include "scanner/ArtworkCache.h"
#include "ui/ArtworkImageQt.h"
#include "ui/DenseTableDelegate.h"
#include "ui/ExtensionCoverRegistry.h"
#include "ui/HeaderLabelStyle.h"
#include "ui/NeighborColumnResizer.h"
#include "ui/NavigableTableView.h"
#include "ui/OverlayScrollBar.h"
#include "ui/PanelBorderStyle.h"
#include "ui/PanelSearchBar.h"
#include "ui/KeybindCatalog.h"
#include "ui/QueueKeybindings.h"
#include "ui/QueueStore.h"
#include "ui/ResponsiveColumnLayout.h"
#include "ui/ResponsiveColumnOptionsDialog.h"
#include "ui/RowHeightWheel.h"
#include "ui/RowReorderSupport.h"
#include "ui/SelectionColors.h"
#include "ui/StarRating.h"
#include "ui/StarRatingDelegate.h"
#include "ui/TrackClipboard.h"
#include "ui/TrackMenuSections.h"

#include <QAbstractItemView>
#include <QAbstractTableModel>
#include <QAction>
#include <QApplication>
#include <QActionGroup>
#include <QCheckBox>
#include <QClipboard>
#include <QDataStream>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QCursor>
#include <QKeyEvent>
#include <QLabel>
#include <QLine>
#include <QLineEdit>
#include <QMenu>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QScrollBar>
#include <QSet>
#include <QSignalBlocker>
#include <QStringList>
#include <QTimer>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>
#include <functional>
#include <utility>

namespace {

constexpr HeaderViewStyle kTableHeaderStyle{
    HeaderLabelStyle{QFont::Normal, true, HeaderLabelTone::Muted, 0.20},
    false,
};

struct ColumnSpec {
    const char *key;
    const char *label;
    int index;
    int sidebarPreferredWidth;
    int fullScreenPreferredWidth;
    int minWidth = 24;
};

constexpr int kQueueTableSettingsSchemaVersion = 2;
constexpr int kCoverColumn = 9;
constexpr int kDateColumn = 10;

constexpr ColumnSpec columns[] = {
    {"position", "#", 0, 49, 24},
    {"title", "Title", 1, 163, 842, 140},
    {"ratingEdit", "Rating", 2, 96, 115, 56},
    {"rating", "Rating (short)", 3, 56, 12, 12},
    {"artist", "Artist", 4, 120, 258},
    {"album", "Album", 5, 120, 483},
    {"duration", "Duration", 6, 70, 67, 24},
    {"year", "Year", 7, 58, 24},
    {"date", "Date", kDateColumn, 92, 96, 60},
    {"track", "Track", 8, 36, 49, 12},
    {"cover", "Art", kCoverColumn, 32, 36, 20},
};

constexpr int kCellHorizontalPadding = 3;

enum QueueRoles {
    TrackRole = Qt::UserRole + 1,
    HoverRatingRole = Qt::UserRole + 2,
    PlayNextOrdinalRole = Qt::UserRole + 3,
};

const ColumnSpec *specForColumn(int column)
{
    for (const ColumnSpec &spec : columns) {
        if (spec.index == column) {
            return &spec;
        }
    }
    return nullptr;
}

int minWidthForColumn(int column)
{
    if (const ColumnSpec *spec = specForColumn(column)) {
        return spec->minWidth;
    }
    return 24;
}

int preferredWidthForColumn(int column, QueueTablePreset preset)
{
    if (const ColumnSpec *spec = specForColumn(column)) {
        return preset == QueueTablePreset::FullScreen
            ? std::max(spec->minWidth, spec->fullScreenPreferredWidth)
            : spec->sidebarPreferredWidth;
    }
    return 60;
}

QString columnKey(int column)
{
    if (const ColumnSpec *spec = specForColumn(column)) {
        return QString::fromLatin1(spec->key);
    }
    return {};
}

ResponsiveColumnPriority defaultPriorityForColumn(int column)
{
    switch (column) {
    case 1:
        return ResponsiveColumnPriority::Keep;
    case 4:
    case 5:
    case 2:
    case kCoverColumn:
        return ResponsiveColumnPriority::Normal;
    default:
        return ResponsiveColumnPriority::HideEarly;
    }
}

QVector<int> queueResponsiveDropOrder()
{
    return {kDateColumn, 7, 0, 3, 8, 6, 2, 5, kCoverColumn, 4, 1};
}

QVector<ResponsiveColumnSpec> responsiveSpecsForPreset(QueueTablePreset preset)
{
    QVector<ResponsiveColumnSpec> specs;
    for (int column : queueResponsiveDropOrder()) {
        if (const ColumnSpec *spec = specForColumn(column)) {
            specs.push_back({
                spec->index,
                QString::fromLatin1(spec->key),
                preferredWidthForColumn(spec->index, preset),
                minWidthForColumn(spec->index),
                defaultPriorityForColumn(spec->index),
                spec->index == 1,
            });
        }
    }
    return specs;
}

QVector<int> defaultVisibleColumnsForPreset(QueueTablePreset preset)
{
    return preset == QueueTablePreset::FullScreen
        ? QVector<int>{4, 8, kCoverColumn, 1, 5, 6, 2}
        : QVector<int>{0, kCoverColumn, 1, 3};
}

QSet<QString> defaultVisibleKeysForPreset(QueueTablePreset preset)
{
    QSet<QString> keys;
    for (int column : defaultVisibleColumnsForPreset(preset)) {
        keys.insert(columnKey(column));
    }
    return keys;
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

QVector<ResponsiveColumnOption> responsiveColumnOptions()
{
    QVector<ResponsiveColumnOption> options;
    for (const ColumnSpec &spec : columns) {
        options.push_back({QString::fromLatin1(spec.key), QString::fromLatin1(spec.label)});
    }
    return options;
}

QString ratingText(int rating0To100)
{
    if (rating0To100 < 0) {
        return {};
    }
    return QStringLiteral("%1 %2").arg(rating0To100 / 20.0, 0, 'f', 1).arg(QChar(0x2605));
}

QString trackNumberText(const Track &track)
{
    if (track.trackNumber > 0) {
        return track.discNumber > 1
            ? QStringLiteral("%1.%2").arg(track.discNumber).arg(track.trackNumber, 2, 10, QLatin1Char('0'))
            : QString::number(track.trackNumber);
    }

    const QString base = QFileInfo(track.filename.isEmpty() ? track.path : track.filename).completeBaseName();
    int end = 0;
    while (end < base.size() && base.at(end).isDigit()) {
        ++end;
    }
    if (end > 0) {
        return base.left(end);
    }
    return {};
}

class QueueTableView final : public NavigableTableView {
public:
    explicit QueueTableView(QWidget *parent = nullptr)
        : NavigableTableView(parent)
    {
    }

    void setPreset(QueueTablePreset preset)
    {
        m_preset = preset;
    }

    void setCurrentPlayingRow(int row)
    {
        if (m_currentPlayingRow == row) {
            return;
        }
        m_currentPlayingRow = row;
        viewport()->update();
    }

    int currentPlayingRow() const
    {
        return m_currentPlayingRow;
    }

protected:
    // The drop-indicator line and internal-move drag handling live in the shared
    // NavigableTableView base (enabled via enableRowReorder()); here we only add
    // the queue-specific playing-row accent on top of the base paint.
    void paintEvent(QPaintEvent *event) override
    {
        NavigableTableView::paintEvent(event);
        if (model() == nullptr) {
            return;
        }
        if (m_currentPlayingRow >= 0 && m_currentPlayingRow < model()->rowCount()) {
            const int y = rowViewportPosition(m_currentPlayingRow);
            const int h = rowHeight(m_currentPlayingRow);
            if (h > 0 && y + h > 0 && y < viewport()->height()) {
                QPainter painter(viewport());
                const QColor color = palette().color(QPalette::Highlight);
                painter.fillRect(QRect(0, y, 3, h), color);
            }
        }
    }

private:
    QueueTablePreset m_preset = QueueTablePreset::Sidebar;
    int m_currentPlayingRow = -1;
};

class QueueItemDelegate final : public QStyledItemDelegate {
public:
    explicit QueueItemDelegate(QObject *parent = nullptr)
        : QStyledItemDelegate(parent)
    {
    }

    void setHoveredRow(int row)
    {
        m_hoveredRow = row;
    }

    void setShowTitleAccent(bool show)
    {
        m_showTitleAccent = show;
    }

    void setCurrentRow(int row)
    {
        m_currentRow = row;
    }

    void setForcePlayingHighlight(bool force)
    {
        m_forcePlayingHighlight = force;
    }

    void setArtworkFitMode(ArtworkFitMode mode)
    {
        m_artworkFitMode = mode;
    }

    ArtworkFitMode artworkFitMode() const
    {
        return m_artworkFitMode;
    }

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        QStyleOptionViewItem opt(option);
        initStyleOption(&opt, index);

        const bool selected = opt.state & QStyle::State_Selected;
        // Hover is strictly row-based (driven by m_hoveredRow, which the view
        // keeps in sync on mouse-move and scroll) — never the single cell under
        // the pointer, so the whole row always highlights.
        const bool hovered = (m_hoveredRow == index.row());
        const bool playing = index.row() == m_currentRow;

        const bool forcePlayingHighlight = playing && m_forcePlayingHighlight;

        // Always paint the opaque row base first so native table styles (e.g.
        // Kvantum) cannot bleed an opaque solid selection fill beneath our
        // translucent highlight tint.
        painter->fillRect(opt.rect, index.row() % 2 == 1
            ? opt.palette.color(QPalette::AlternateBase)
            : opt.palette.color(QPalette::Base));

        if (forcePlayingHighlight) {
            painter->fillRect(opt.rect, SelectionColors::tablePlayingFill(opt));
            if (hovered) {
                painter->fillRect(opt.rect, SelectionColors::tableHoverFill(opt));
            }
        } else if (selected) {
            painter->fillRect(opt.rect, SelectionColors::tableSelectedFill(opt));
        } else if (playing) {
            painter->fillRect(opt.rect, SelectionColors::tablePlayingFill(opt));
            if (hovered) {
                painter->fillRect(opt.rect, SelectionColors::tableHoverFill(opt));
            }
        } else if (hovered) {
            painter->fillRect(opt.rect, SelectionColors::tableHoverFill(opt));
        }

        if (selected && !forcePlayingHighlight) {
            SelectionColors::applyTableSelectedPalette(&opt);
        } else {
            opt.state &= ~QStyle::State_MouseOver;
        }
        opt.state &= ~QStyle::State_MouseOver;
        opt.state &= ~QStyle::State_Selected;
        // The style otherwise paints a focus rectangle (a faint rounded outline)
        // on the clicked cell. We draw our own selection/hover fills, so suppress
        // it, matching DenseTableDelegate in the library track tables.
        opt.state &= ~QStyle::State_HasFocus;
        opt.features &= ~QStyleOptionViewItem::Alternate;
        opt.backgroundBrush = Qt::NoBrush;
        if (index.column() == kCoverColumn) {
            const QVariant coverVar = index.data(TrackTableRoles::CoverArtRole);
            const QPixmap pm = coverVar.canConvert<QPixmap>() ? coverVar.value<QPixmap>() : QPixmap{};
            paintTableCoverThumbnail(painter, opt.rect, pm, opt.palette, m_artworkFitMode);
            return;
        }
        if (index.data(TrackTableRoles::MutedTextRole).toBool()) {
            opt.palette.setColor(QPalette::Text, opt.palette.color(QPalette::Disabled, QPalette::Text));
        }
        opt.displayAlignment = opt.displayAlignment | Qt::AlignVCenter;
        if (index.column() == 6 || index.column() == 8) {
            opt.displayAlignment = Qt::AlignRight | Qt::AlignVCenter;
        }
        if (playing && index.column() == 1) {
            opt.font.setWeight(QFont::DemiBold);
        }
        const int hPad = opt.rect.height() <= 22 ? kCellHorizontalPadding : 6;
        opt.rect.adjust(hPad, 0, -hPad, 0);
        QStyledItemDelegate::paint(painter, opt, index);

        if (m_showTitleAccent && index.column() == 1) {
            const int ordinal = index.data(PlayNextOrdinalRole).toInt();
            if (ordinal > 0) {
                painter->save();
                QColor color = option.palette.color(QPalette::Highlight);
                color.setAlpha(selected ? 190 : 140);
                painter->setPen(color);
                QFont f = painter->font();
                f.setPointSizeF(f.pointSizeF() * 0.8);
                painter->setFont(f);
                painter->drawText(opt.rect.adjusted(0, 0, -4, 0),
                                  Qt::AlignRight | Qt::AlignVCenter,
                                  QString::number(ordinal));
                painter->restore();
            }
        }
    }

private:
    int m_hoveredRow = -1;
    int m_currentRow = -1;
    bool m_showTitleAccent = false;
    bool m_forcePlayingHighlight = false;
    ArtworkFitMode m_artworkFitMode = ArtworkFitMode::Fit;
};

class QueueTableModel final : public QAbstractTableModel {
public:
    explicit QueueTableModel(QObject *parent = nullptr)
        : QAbstractTableModel(parent)
    {
    }

    void setStore(QueueStore *store)
    {
        if (m_store == store) {
            return;
        }
        if (m_store != nullptr) {
            disconnect(m_store, nullptr, this, nullptr);
        }
        m_store = store;
        if (m_store != nullptr) {
            connect(m_store, &QueueStore::tracksAboutToReset, this, [this]() { beginResetModel(); });
            connect(m_store, &QueueStore::tracksReset, this, [this]() {
                m_hoverRatings.fill(StarRating::unset, rowCount());
                endResetModel();
            });
            connect(m_store, &QueueStore::trackChanged, this, [this](int row) {
                if (row >= 0 && row < rowCount()) {
                    emit dataChanged(index(row, 0), index(row, columnCount() - 1));
                }
            });
            connect(m_store, &QueueStore::playNextRangeChanged, this, [this]() {
                if (rowCount() > 0) {
                    emit dataChanged(index(0, 0), index(rowCount() - 1, 1));
                }
            });
        }
        beginResetModel();
        m_hoverRatings.fill(StarRating::unset, rowCount());
        endResetModel();
    }

    void setServiceRouting(std::shared_ptr<const ServiceRoutingTable> routing)
    {
        m_serviceRouting = std::move(routing);
        if (rowCount() > 0) emit dataChanged(index(0, 0), index(rowCount() - 1, columnCount() - 1));
    }

    void setPickReasonResolver(std::function<QString(const QString &)> resolver)
    {
        m_pickReasonResolver = std::move(resolver);
    }

    void setCoverLookup(std::function<QPixmap(int, const Track &)> lookup)
    {
        m_coverLookup = std::move(lookup);
    }

    void notifyCoverRows(const QVector<int> &rows)
    {
        for (int row : rows) {
            if (row >= 0 && row < rowCount()) {
                const QModelIndex idx = index(row, kCoverColumn);
                emit dataChanged(idx, idx, {TrackTableRoles::CoverArtRole});
            }
        }
    }

    void notifyCoverForMedia(const QString &mediaPath, const QString &refKey, const QString &albumKey)
    {
        if (!m_store) return;
        const auto &tracks = m_store->tracks();
        for (int row = 0; row < tracks.size(); ++row) {
            const Track &t = tracks.at(row);
            bool match = !mediaPath.isEmpty() && t.path == mediaPath;
            if (!match && t.hasServiceSource()) {
                const auto route = m_serviceRouting ? m_serviceRouting->routeTrack(t) : ServiceRouteResult{};
                if (!mediaPath.isEmpty() && !route.uri.isEmpty() && route.uri == mediaPath) {
                    match = true;
                } else if (!refKey.isEmpty() || !albumKey.isEmpty()) {
                    const auto conn = m_serviceRouting ? m_serviceRouting->artworkConnection(route) : t.extensionConnectionId;
                    const auto ref = MediaRef::fromUri(t.path);
                    const auto ext = m_serviceRouting ? route.extensionId : ref ? ref->extensionId : QString{};
                    match = (!refKey.isEmpty() && ExtensionCoverRegistry::refKey(ext, t.extensionArtworkRef, conn) == refKey)
                        || (!albumKey.isEmpty() && ExtensionCoverRegistry::albumKey(ext, t.extensionAlbumKey, conn) == albumKey);
                }
            }
            if (match) {
                const QModelIndex idx = index(row, kCoverColumn);
                emit dataChanged(idx, idx, {TrackTableRoles::CoverArtRole});
            }
        }
    }

    int rowCount(const QModelIndex &parent = {}) const override
    {
        return parent.isValid() || m_store == nullptr ? 0 : static_cast<int>(m_store->tracks().size());
    }

    int columnCount(const QModelIndex &parent = {}) const override
    {
        return parent.isValid() ? 0 : 11;
    }

    QVariant headerData(int section, Qt::Orientation orientation, int role) const override
    {
        if (orientation != Qt::Horizontal) {
            return {};
        }
        if (const QVariant styleData = headerLabelStyleData(role, kTableHeaderStyle.labels); styleData.isValid()) {
            return styleData;
        }
        if (role == Qt::TextAlignmentRole && section == kCoverColumn) {
            return QVariant::fromValue(Qt::Alignment(Qt::AlignCenter));
        }
        if (role != Qt::DisplayRole) {
            return {};
        }
        if (const ColumnSpec *spec = specForColumn(section)) {
            return QString::fromLatin1(spec->label);
        }
        return {};
    }

    QVariant data(const QModelIndex &index, int role) const override
    {
        if (m_store == nullptr || !index.isValid() || index.row() < 0 || index.row() >= m_store->tracks().size()) {
            return {};
        }

        const Track &track = m_store->tracks().at(index.row());
        if (role == TrackTableRoles::CoverArtRole && index.column() == kCoverColumn) {
            return QVariant::fromValue(m_coverLookup ? m_coverLookup(index.row(), track) : QPixmap{});
        }
        if (role == Qt::TextAlignmentRole && index.column() == kCoverColumn) {
            return QVariant::fromValue(Qt::Alignment(Qt::AlignCenter));
        }
        const bool routeRole = role == Qt::ToolTipRole || role == Qt::ForegroundRole
            || role == Qt::DisplayRole || role == TrackTableRoles::MutedTextRole;
        const auto route = m_serviceRouting && routeRole && track.hasServiceSource()
            ? m_serviceRouting->routeTrack(track)
            : ServiceRouteResult{.status = ServiceRouteResult::Status::Routed,
                                 .extensionId = {}, .connectionId = {}, .service = {},
                                 .uri = {}, .candidates = {}, .message = {}};
        const QString wait = m_serviceRouting && routeRole ? m_serviceRouting->playbackWaitReason(track, route) : QString{};
        const bool routeBlocked = route.status != ServiceRouteResult::Status::Routed || !wait.isEmpty();
        if (role == TrackTableRoles::MutedTextRole) return routeBlocked;
        if (role == Qt::ForegroundRole && routeBlocked)
            return QApplication::palette().color(QPalette::Disabled, QPalette::Text);
        if (role == Qt::ToolTipRole) {
            const auto stall = m_store->playbackStallReason(track);
            if (!stall.isEmpty()) return stall;
            if (routeBlocked) return wait.isEmpty() ? route.message : wait;
            if ((index.column() == 2 || index.column() == 3) && (track.localCatalogue || track.localFile)
                && track.effectiveRating0To100 >= 0)
                return StarRating::exactText(track.effectiveRating0To100);
            if (m_pickReasonResolver) {
                const QString reason = m_pickReasonResolver(track.path);
                if (!reason.isEmpty()) {
                    return reason;
                }
            }
            return {};
        }
        if (role == TrackRole) {
            return QVariant::fromValue(track);
        }
        if (role == PlayNextOrdinalRole) {
            return playNextOrdinalForRow(index.row());
        }
        if (index.column() == 2 && role == Qt::UserRole) {
            return track.effectiveRating0To100;
        }
        if (index.column() == 2 && role == HoverRatingRole) {
            return m_hoverRatings.value(index.row(), StarRating::unset);
        }
        if (role == Qt::TextAlignmentRole && (index.column() == 6 || index.column() == 8)) {
            return QVariant::fromValue(Qt::Alignment(Qt::AlignRight | Qt::AlignVCenter));
        }
        if (role == Qt::ForegroundRole && track.missing) {
            return QColor(180, 48, 48);
        }
        if (role != Qt::DisplayRole) {
            return {};
        }

        switch (index.column()) {
        case 0: {
            if (m_showPlayNextBadge) {
                const int ordinal = playNextOrdinalForRow(index.row());
                if (ordinal > 0) {
                    return QStringLiteral("▸%1").arg(ordinal);
                }
            }
            if (track.missing) {
                return QStringLiteral("×");
            }
            return QString::number(index.row() + 1);
        }
        case 1:
            if (const auto stall = m_store->playbackStallReason(track); !stall.isEmpty())
                return QStringLiteral("%1 (%2)").arg(trackdisplay::title(track), stall);
            if (routeBlocked) return QStringLiteral("⊘ %1").arg(trackdisplay::title(track));
            return track.missing ? QStringLiteral("× %1").arg(trackdisplay::title(track)) : trackdisplay::title(track);
        case 2:
            return {};
        case 3:
            return ratingText(track.localCatalogue || track.localFile
                ? Rating::normalized0To100(track.effectiveRating0To100) : track.effectiveRating0To100);
        case 4:
            return trackdisplay::artist(track);
        case 5:
            return track.albumTitle;
        case 6:
            return humanquantity::formatDuration(track.durationMs);
        case 7:
            return trackdisplay::year(track);
        case 8:
            return trackNumberText(track);
        case kCoverColumn:
            return QString();
        case kDateColumn:
            return trackdisplay::date(track);
        default:
            return {};
        }
    }

    bool setData(const QModelIndex &index, const QVariant &value, int role) override
    {
        if (!index.isValid() || index.column() != 2 || role != HoverRatingRole || index.row() >= m_hoverRatings.size()) {
            return false;
        }
        m_hoverRatings[index.row()] = value.toInt();
        emit dataChanged(index, index, {HoverRatingRole});
        return true;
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
        return {QString::fromLatin1(RowReorder::queueMimeType)};
    }

    // Drag source only — the actual drop is handled by NavigableTableView's
    // reorder support, which emits rowsReorderRequested with these rows.
    QMimeData *mimeData(const QModelIndexList &indexes) const override
    {
        return RowReorder::encode(QString::fromLatin1(RowReorder::queueMimeType),
                                  RowReorder::rowsFromIndexes(indexes));
    }

    void setShowPlayNextBadge(bool show)
    {
        if (m_showPlayNextBadge == show) {
            return;
        }
        m_showPlayNextBadge = show;
        if (rowCount() > 0) {
            emit dataChanged(index(0, 0), index(rowCount() - 1, 0), {Qt::DisplayRole});
        }
    }

private:
    int playNextOrdinalForRow(int row) const
    {
        if (m_store == nullptr || m_store->playNextBegin() < 0 || m_store->playNextEnd() <= m_store->playNextBegin()
            || row < m_store->playNextBegin() || row >= m_store->playNextEnd()) {
            return 0;
        }
        return row - m_store->playNextBegin() + 1;
    }

    std::shared_ptr<const ServiceRoutingTable> m_serviceRouting;
    QueueStore *m_store = nullptr;
    std::function<QString(const QString &)> m_pickReasonResolver;
    std::function<QPixmap(int, const Track &)> m_coverLookup;
    QVector<int> m_hoverRatings;
    bool m_showPlayNextBadge = true;
};

} // namespace

QueueTable::QueueTable(QueueTablePreset preset, QWidget *parent)
    : QWidget(parent)
    , m_preset(preset)
    , m_keyBindings(queueBindingMapForProfile(defaultQueueKeyBindingProfileName()))
    , m_keyBindingProfileName(defaultQueueKeyBindingProfileName())
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    m_annotationFailureBanner = new ReadFailureBanner(this);
    m_annotationFailureBanner->setObjectName(QStringLiteral("QueueAnnotationFailureBanner"));
    connect(m_annotationFailureBanner, &ReadFailureBanner::retryRequested,
            this, &QueueTable::annotationRetryRequested);
    layout->addWidget(m_annotationFailureBanner);

    auto *queueModel = new QueueTableModel(this);
    queueModel->setCoverLookup([this](int row, const Track &track) { return coverForRow(row, track); });
    ExtensionCoverRegistry::instance().subscribe(
        this, [this](const QString &mediaPath, const QString &refKey, const QString &albumKey) {
            onExtensionCoverStored(mediaPath, refKey, albumKey);
        });
    auto *queueView = new QueueTableView(this);
    m_model = queueModel;
    m_view = queueView;
    queueView->setPreset(preset);
    m_view->setModel(m_model);
    m_view->setEditTriggers(QAbstractItemView::NoEditTriggers);
    queueView->enableRowReorder(QString::fromLatin1(RowReorder::queueMimeType));
    m_itemDelegate = new QueueItemDelegate(this);
    static_cast<QueueItemDelegate *>(m_itemDelegate)->setForcePlayingHighlight(preset == QueueTablePreset::Sidebar);
    m_view->setItemDelegate(m_itemDelegate);
    m_ratingDelegate = new StarRatingDelegate(this);
    m_view->setItemDelegateForColumn(2, m_ratingDelegate);
    m_view->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_view->setShowGrid(false);
    m_view->setWordWrap(false);
    m_view->setMouseTracking(true);
    m_view->viewport()->setMouseTracking(true);
    // A scroll slides a different row under a stationary cursor with no
    // mouse-move; re-derive the hovered row from the cursor on every scroll.
    connect(queueView, &NavigableTableView::contentsScrolled, this, &QueueTable::updateHoverFromCursor);
    m_view->verticalHeader()->setVisible(false);
    m_view->verticalHeader()->setDefaultSectionSize(preset == QueueTablePreset::FullScreen ? 20 : 18);
    m_view->verticalHeader()->setMinimumSectionSize(18);
    m_view->horizontalHeader()->setFixedHeight(20);
    m_view->horizontalHeader()->setMinimumSectionSize(8);
    m_view->horizontalHeader()->setSectionsMovable(true);
    m_view->horizontalHeader()->setContextMenuPolicy(Qt::CustomContextMenu);
    m_view->horizontalHeader()->setStretchLastSection(false);
    m_view->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    applyHeaderViewStyle(m_view->horizontalHeader(), kTableHeaderStyle);
    m_view->setAlternatingRowColors(true);
    m_view->setContextMenuPolicy(Qt::CustomContextMenu);
    m_view->installEventFilter(this);
    m_view->viewport()->installEventFilter(this);
    if (preset == QueueTablePreset::FullScreen) {
        queueView->setMainPanelActive(true);
    }
    layout->addWidget(m_view, 1);

    m_loadMoreFooter = new QWidget(this);
    m_loadMoreFooter->setObjectName(QStringLiteral("QueueLoadMoreFooter"));
    auto *footerLayout = new QHBoxLayout(m_loadMoreFooter);
    footerLayout->setContentsMargins(6, 4, 6, 4);
    footerLayout->setSpacing(0);
    m_loadMoreButton = new QPushButton(QStringLiteral("Load more tracks"), m_loadMoreFooter);
    m_loadMoreButton->setObjectName(QStringLiteral("QueueLoadMoreButton"));
    m_loadMoreButton->setCursor(Qt::PointingHandCursor);
    m_loadMoreButton->setFlat(true);
    connect(m_loadMoreButton, &QPushButton::clicked, this, &QueueTable::loadMoreRequested);
    footerLayout->addWidget(m_loadMoreButton, 1);
    m_loadMoreFooter->setVisible(false);
    layout->addWidget(m_loadMoreFooter);

    m_autoplayBar = new QWidget(this);
    m_autoplayBar->setObjectName(QStringLiteral("QueueAutoplayBar"));
    auto *autoplayLayout = new QHBoxLayout(m_autoplayBar);
    autoplayLayout->setContentsMargins(8, 3, 8, 3);
    autoplayLayout->setSpacing(6);
    m_autoplayCheck = new QCheckBox(QStringLiteral("Autoplay"), m_autoplayBar);
    m_autoplayCheck->setObjectName(QStringLiteral("QueueAutoplayCheckBox"));
    m_autoplayCheck->setCursor(Qt::PointingHandCursor);
    m_autoplayCheck->setToolTip(QStringLiteral(
        "Automatically add similar tracks when playback nears the end of the queue"));
    connect(m_autoplayCheck, &QCheckBox::toggled, this, &QueueTable::autoplayToggled);
    autoplayLayout->addWidget(m_autoplayCheck);
    autoplayLayout->addStretch(1);
    layout->addWidget(m_autoplayBar);

    applyLoadMoreFooterStyle();

    if (preset == QueueTablePreset::FullScreen) {
        m_search = new PanelSearchBar(this);
        m_search->setLabel(QStringLiteral("Queue"));
        PanelSearchBar::Providers providers;
        providers.documents = [this] {
            return m_store == nullptr ? QVector<Search::MatchDocument>() : m_store->searchDocuments();
        };
        providers.rowCount = [this] { return rowCount(); };
        providers.currentRow = [this] { return currentRow(); };
        providers.setCurrentRow = [this](int row) { setCurrentRow(row); };
        providers.focusList = [this] { navigationWidget()->setFocus(); };
        m_search->setProviders(providers);
        layout->addWidget(m_search);
        applyKeyBindings();
    }

    m_columnLayout = new ResponsiveColumnLayout(m_view, responsiveSpecsForPreset(preset), this);
    applyPresetDefaults();

    connect(m_view, &QTableView::doubleClicked, this, [this](const QModelIndex &index) {
        if (index.isValid()) {
            emit trackActivated(index.row());
        }
    });
    connect(m_view->horizontalHeader(), &QHeaderView::customContextMenuRequested, this, &QueueTable::showHeaderMenu);
    connect(m_view->horizontalHeader(), &QHeaderView::sectionMoved, this, [this]() {
        emit viewSettingsChanged();
    });
    auto *queueColumnResizer = NeighborColumnResizer::install(
        m_view->horizontalHeader(), [](int column) { return minWidthForColumn(column); });
    connect(queueColumnResizer, qOverload<int, int>(&NeighborColumnResizer::columnResized), this, [this](int leftLogical, int rightLogical) {
        m_columnLayout->updateBaselineWidthsForResize(leftLogical, rightLogical);
    });
    connect(m_columnLayout, &ResponsiveColumnLayout::layoutSettingsChanged, this, [this]() {
        emit viewSettingsChanged();
    });
    connect(m_view->verticalScrollBar(), &QScrollBar::rangeChanged, this, [this](int, int) {
        m_columnLayout->relayout();
        scheduleRestoreScrollToCurrentRow();
    });
    connect(m_view, &QWidget::customContextMenuRequested, this, &QueueTable::showQueueMenu);
    connect(queueView, &NavigableTableView::rowsReorderRequested, this,
            [this](const QVector<int> &rows, int destinationRow) {
                CoreCommand command; command.kind = CoreCommand::Kind::MoveRows;
                command.destination = destinationRow; command.row.queueRevision = m_dragRevision;
                for (const int row : rows) command.rows.append(m_dragRows.value(row, RowRef{m_dragRevision, row, {}, {}, {}}));
                emit queueCommandRequested(command);
            });
    connect(m_ratingDelegate, &StarRatingDelegate::ratingEdited, this, [this](const QModelIndex &index, int rating) {
        const Track track = index.data(TrackRole).value<Track>();
        if (!track.path.isEmpty()) {
            emit trackRatingChanged(track, rating);
        }
    });
    OverlayScrollBar::install(m_view);
}

void QueueTable::setTableTopBorderVisible(bool visible)
{
    setTableBorders(visible ? panelTopBorder() : panelNoBorders());
}

void QueueTable::setQueueIsPlaylistSourced(bool sourced)
{
    m_queueIsPlaylistSourced = sourced;
}

void QueueTable::setExtensionRadioProviders(const QVector<QPair<QString, QString>> &providers)
{
    m_extensionRadioProviders = providers;
}

void QueueTable::setExtensionFeedbackProviders(const QSet<QString> &extensionIds)
{
    m_extensionFeedbackProviders = extensionIds;
}

void QueueTable::setTableBorders(PanelBorderEdges edges)
{
    if (m_tableBorders == edges) {
        return;
    }

    m_tableBorders = edges;
    applyTableFrameStyle();
}

void QueueTable::setQueueStore(QueueStore *store)
{
    if (m_store == store) {
        return;
    }
    if (m_store != nullptr) {
        disconnect(m_store, nullptr, this, nullptr);
    }
    m_store = store;
    static_cast<QueueTableModel *>(m_model)->setStore(store);
    if (m_store == nullptr) {
        return;
    }
    connect(m_store, &QueueStore::tracksReset, this, [this]() {
        ++m_artGeneration;
        m_pendingArtTokens.clear();
        m_artTokenRows.clear();
        for (auto it = m_missingArtTokens.begin(); it != m_missingArtTokens.end();) {
            if (it->startsWith(QStringLiteral("ext|"))) it = m_missingArtTokens.erase(it);
            else ++it;
        }
        if (m_movedRows.has_value()) {
            const MovedRows moved = *m_movedRows;
            m_movedRows.reset();
            const int last = std::min(moved.first + moved.count, rowCount()) - 1;
            if (moved.first >= 0 && moved.first <= last) {
                setCurrentRow(std::clamp(moved.cursor, moved.first, last), moved.direction);
                if (QItemSelectionModel *selection = m_view->selectionModel(); selection != nullptr) {
                    selection->select(QItemSelection(m_model->index(moved.first, 0), m_model->index(last, 0)),
                                      QItemSelectionModel::Select | QItemSelectionModel::Rows);
                }
            }
        }
        const int row = currentRow();
        if (row < 0 && rowCount() > 0) {
            setCurrentRow(std::max(0, m_store->currentIndex()));
        }
        QTimer::singleShot(0, this, [this]() {
            if (m_preset == QueueTablePreset::Sidebar || m_view->isVisible()) {
                m_columnLayout->relayout();
            }
            scheduleRestoreScrollToCurrentRow();
        });
        // Recompute matches against the new queue contents without yanking the
        // cursor; the status line stays accurate while a search is open.
        if (m_search != nullptr) {
            m_search->refresh();
        }
    });
    connect(m_store, &QueueStore::trackChanged, this, [this](int row) {
        if (m_store == nullptr || row < 0 || row >= m_store->tracks().size()) return;
        const Track &track = m_store->tracks().at(row);
        if (!track.extensionArtworkRef.isEmpty()) {
            QString extId;
            QString connectionId = track.extensionConnectionId;
            if (m_serviceRouting && track.hasServiceSource()) {
                const auto route = m_serviceRouting->routeTrack(track);
                if (route.status == ServiceRouteResult::Status::Routed) {
                    extId = route.extensionId;
                    connectionId = m_serviceRouting->artworkConnection(route);
                }
            }
            if (extId.isEmpty()) {
                if (const auto ref = MediaRef::fromUri(track.path)) extId = ref->extensionId;
            }
            if (!extId.isEmpty()) {
                m_missingArtTokens.remove(QStringLiteral("ext|") + extId + QLatin1Char('|')
                    + connectionId + QLatin1Char('|') + track.extensionArtworkRef);
            }
        }
    });
    connect(m_store, &QueueStore::currentIndexChanged, this, [this](int index) {
        static_cast<QueueTableView *>(m_view)->setCurrentPlayingRow(index);
        static_cast<QueueItemDelegate *>(m_itemDelegate)->setCurrentRow(index);
        m_ratingDelegate->setPlayingRow(index);
        m_view->viewport()->update();
    });
    static_cast<QueueTableView *>(m_view)->setCurrentPlayingRow(store->currentIndex());
    static_cast<QueueItemDelegate *>(m_itemDelegate)->setCurrentRow(store->currentIndex());
    m_ratingDelegate->setPlayingRow(store->currentIndex());
}

void QueueTable::setArtworkCache(ArtworkCache *cache)
{
    if (m_artworkCache == cache) return;
    if (m_artworkCache) disconnect(m_artworkCache, nullptr, this, nullptr);
    m_artworkCache = cache;
    ++m_artGeneration;
    m_pendingArtTokens.clear();
    m_missingArtTokens.clear();
    m_artTokenRows.clear();
    if (m_artworkCache) {
        connect(m_artworkCache, &ArtworkCache::artworkReady, this, &QueueTable::onArtworkReady);
        connect(m_artworkCache, &ArtworkCache::artworkMissing, this, &QueueTable::onArtworkMissing);
    }
    m_view->viewport()->update();
}

void QueueTable::setExtensionArtworkFetcher(std::function<void(const Track &, std::function<void(QImage)>)> fetcher)
{
    m_extensionArtworkFetcher = std::move(fetcher);
    m_view->viewport()->update();
}

void QueueTable::clearMissingExtensionArtwork()
{
    bool removedAny = false;
    for (auto it = m_missingArtTokens.begin(); it != m_missingArtTokens.end();) {
        if (it->startsWith(QStringLiteral("ext|"))) {
            it = m_missingArtTokens.erase(it);
            removedAny = true;
        } else {
            ++it;
        }
    }
    if (removedAny && m_view && m_view->viewport()) {
        m_view->viewport()->update();
    }
}

void QueueTable::setArtworkFitMode(ArtworkFitMode mode, bool emitChanged)
{
    auto *delegate = static_cast<QueueItemDelegate *>(m_itemDelegate);
    if (!delegate || delegate->artworkFitMode() == mode) return;
    delegate->setArtworkFitMode(mode);
    m_view->viewport()->update();
    if (emitChanged) emit viewSettingsChanged();
}

ArtworkFitMode QueueTable::artworkFitMode() const
{
    return static_cast<const QueueItemDelegate *>(m_itemDelegate)->artworkFitMode();
}

void QueueTable::setLoadMoreState(bool hasMore, bool loading, bool dynamicFeed)
{
    if (!m_loadMoreFooter || !m_loadMoreButton) return;
    m_loadMoreFooter->setVisible(hasMore);
    m_loadMoreButton->setEnabled(!loading);
    if (dynamicFeed) {
        m_loadMoreButton->setText(loading
            ? QStringLiteral("Getting more tracks...")
            : QStringLiteral("Get more tracks"));
    } else {
        m_loadMoreButton->setText(loading
            ? QStringLiteral("Loading more tracks...")
            : QStringLiteral("Load more tracks"));
    }
}

void QueueTable::setAutoplayEnabled(bool enabled)
{
    if (!m_autoplayCheck || m_autoplayCheck->isChecked() == enabled) return;
    const QSignalBlocker blocker(m_autoplayCheck);
    m_autoplayCheck->setChecked(enabled);
}

bool QueueTable::autoplayEnabled() const
{
    return m_autoplayCheck != nullptr && m_autoplayCheck->isChecked();
}

void QueueTable::applyLoadMoreFooterStyle()
{
    const QPalette pal = QApplication::palette(this);
    const QColor border = pal.color(QPalette::Mid);
    const QColor text = pal.color(QPalette::Text);
    const QColor hover = pal.color(QPalette::AlternateBase);
    if (m_loadMoreFooter && m_loadMoreButton) {
        m_loadMoreFooter->setStyleSheet(QStringLiteral(
            "#QueueLoadMoreFooter { border-top: 1px solid rgba(%1,%2,%3,70); }"
            "#QueueLoadMoreButton { padding: 4px 10px; border-radius: 4px; color: rgba(%4,%5,%6,210); font-size: 12px; }"
            "#QueueLoadMoreButton:hover { background: rgba(%7,%8,%9,180); }"
            "#QueueLoadMoreButton:disabled { color: rgba(%4,%5,%6,115); }")
            .arg(border.red()).arg(border.green()).arg(border.blue())
            .arg(text.red()).arg(text.green()).arg(text.blue())
            .arg(hover.red()).arg(hover.green()).arg(hover.blue()));
    }
    if (m_autoplayBar && m_autoplayCheck) {
        m_autoplayBar->setStyleSheet(QStringLiteral(
            "#QueueAutoplayBar { border-top: 1px solid rgba(%1,%2,%3,55); }"
            "#QueueAutoplayCheckBox { color: rgba(%4,%5,%6,185); font-size: 11px; spacing: 5px; }"
            "#QueueAutoplayCheckBox:hover { color: rgba(%4,%5,%6,240); }")
            .arg(border.red()).arg(border.green()).arg(border.blue())
            .arg(text.red()).arg(text.green()).arg(text.blue()));
    }
}

QPixmap QueueTable::coverForRow(int row, const Track &track)
{
    if (track.path.isEmpty()) return {};
    if (track.hasServiceSource()) {
        const auto ref = MediaRef::fromUri(track.path);
        const auto route = m_serviceRouting ? m_serviceRouting->routeTrack(track)
            : ServiceRouteResult{.status = ServiceRouteResult::Status::Routed,
                                 .extensionId = ref ? ref->extensionId : QString{},
                                 .connectionId = track.extensionConnectionId,
                                 .service = {}, .uri = {}, .candidates = {}, .message = {}};
        if (route.status != ServiceRouteResult::Status::Routed) return {};
        const auto &extId = route.extensionId;
        const auto connectionId = m_serviceRouting ? m_serviceRouting->artworkConnection(route) : route.connectionId;
        const QString mediaPath = !route.uri.isEmpty() ? route.uri : track.path;
        const QPixmap cached = ExtensionCoverRegistry::instance().lookup(
            mediaPath, extId, track.extensionArtworkRef, track.extensionAlbumKey, connectionId);
        if (!cached.isNull()) return cached;
        if (m_extensionArtworkFetcher && !extId.isEmpty() && !track.extensionArtworkRef.isEmpty()) {
            const QString fetchKey = QStringLiteral("ext|") + extId + QLatin1Char('|') + connectionId + QLatin1Char('|') + track.extensionArtworkRef;
            if (!m_pendingArtTokens.contains(fetchKey) && !m_missingArtTokens.contains(fetchKey)) {
                m_pendingArtTokens.insert(fetchKey);
                const QPointer<QueueTable> guard(this);
                const QString artRef = track.extensionArtworkRef;
                const QString albumKey = track.extensionAlbumKey;
                m_extensionArtworkFetcher(track, [guard, fetchKey, mediaPath, extId, artRef, albumKey, connectionId](QImage img) {
                    if (!guard) return;
                    guard->m_pendingArtTokens.remove(fetchKey);
                    if (!img.isNull()) {
                        ExtensionCoverRegistry::instance().remember(
                            mediaPath, extId, artRef, QPixmap::fromImage(img), albumKey, connectionId);
                    } else {
                        guard->m_missingArtTokens.insert(fetchKey);
                    }
                });
            }
        }
        return {};
    }

    const QString token = track.path;
    const auto it = m_localCoverCache.constFind(token);
    if (it != m_localCoverCache.cend()) return it.value();
    if (!m_artworkCache || m_missingArtTokens.contains(token)) return {};
    auto &rows = m_artTokenRows[token];
    if (!rows.contains(row)) rows.append(row);
    if (!m_pendingArtTokens.contains(token)) {
        m_pendingArtTokens.insert(token);
        const QString dir = QFileInfo(track.path).absolutePath();
        m_artworkCache->requestArtwork(token, dir, track.path, 128, m_artGeneration);
    }
    return {};
}

void QueueTable::onArtworkReady(const QString &token, const ArtworkImage &image, quint64 generation)
{
    if (generation != m_artGeneration) return;
    m_pendingArtTokens.remove(token);
    const QVector<int> rows = m_artTokenRows.take(token);
    if (image.isNull()) {
        m_missingArtTokens.insert(token);
        return;
    }
    if (m_localCoverCache.size() >= 600) m_localCoverCache.clear();
    m_localCoverCache.insert(token, QPixmap::fromImage(artworkImageToQImage(image)));
    static_cast<QueueTableModel *>(m_model)->notifyCoverRows(rows);
}

void QueueTable::onArtworkMissing(const QString &token, quint64 generation)
{
    if (generation != m_artGeneration) return;
    m_pendingArtTokens.remove(token);
    m_artTokenRows.remove(token);
    m_missingArtTokens.insert(token);
}

void QueueTable::onExtensionCoverStored(const QString &mediaPath, const QString &refKey, const QString &albumKey)
{
    static_cast<QueueTableModel *>(m_model)->notifyCoverForMedia(mediaPath, refKey, albumKey);
}

void QueueTable::setServiceRouting(std::shared_ptr<const ServiceRoutingTable> routing)
{
    if (m_serviceRouting == routing || (m_serviceRouting && routing && *m_serviceRouting == *routing)) return;
    m_serviceRouting = std::move(routing);
    clearMissingExtensionArtwork();
    static_cast<QueueTableModel *>(m_model)->setServiceRouting(m_serviceRouting);
}

void QueueTable::setPickReasonResolver(std::function<QString(const QString &)> resolver)
{
    static_cast<QueueTableModel *>(m_model)->setPickReasonResolver(std::move(resolver));
}

void QueueTable::setTrackFlagResolver(std::function<std::optional<bool>(const Track &, const QString &)> resolver)
{
    m_trackFlagResolver = std::move(resolver);
}

void QueueTable::setAnnotationLoadError(const Async::Error &error, bool refreshFailed)
{
    if (m_annotationFailureBanner != nullptr) {
        m_annotationFailureBanner->showError(error, refreshFailed);
    }
}

void QueueTable::clearAnnotationLoadError()
{
    if (m_annotationFailureBanner != nullptr) {
        m_annotationFailureBanner->clearError();
    }
}

bool QueueTable::hasAnnotationLoadError() const
{
    return m_annotationFailureBanner != nullptr && m_annotationFailureBanner->hasError();
}

QString QueueTable::viewSettingsJson() const
{
    QJsonArray visibleColumns;
    const QSet<QString> userVisible = m_columnLayout->userVisibleColumns();
    for (const ColumnSpec &spec : columns) {
        if (userVisible.contains(QString::fromLatin1(spec.key))) {
            visibleColumns.append(QString::fromLatin1(spec.key));
        }
    }

    QJsonObject root;
    root.insert(QStringLiteral("schemaVersion"), kQueueTableSettingsSchemaVersion);
    root.insert(QStringLiteral("visibleColumns"), visibleColumns);
    root.insert(QStringLiteral("headerHeight"), m_view->horizontalHeader()->height());
    root.insert(QStringLiteral("rowHeight"), m_view->verticalHeader()->defaultSectionSize());
    root.insert(QStringLiteral("artworkFitMode"), artworkFitModeToString(artworkFitMode()));
    root.insert(QStringLiteral("headerState"), QString::fromLatin1(m_view->horizontalHeader()->saveState().toBase64()));
    m_columnLayout->writeSavedWidthsJson(&root);
    m_columnLayout->writePrioritiesJson(&root);
    m_columnLayout->writeMinimumWidthsJson(&root);
    m_columnLayout->writeDropOrderJson(&root);
    root.insert(QStringLiteral("currentRow"), currentRow());
    root.insert(QStringLiteral("showPlayNextBadge"), m_showPlayNextBadge);
    root.insert(QStringLiteral("showPlayNextTitleAccent"),
                m_preset == QueueTablePreset::FullScreen && m_showPlayNextTitleAccent);
    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact));
}

void QueueTable::applyViewSettingsJson(const QString &json)
{
    if (json.isEmpty()) {
        return;
    }

    const QJsonObject root = QJsonDocument::fromJson(json.toUtf8()).object();
    const int schemaVersion = root.value(QStringLiteral("schemaVersion")).toInt(1);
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
    if (schemaVersion < kQueueTableSettingsSchemaVersion) {
        visibleKeys.insert(QStringLiteral("cover"));
    }

    setHeaderHeight(root.value(QStringLiteral("headerHeight")).toInt(20));
    const int defaultRowHeight = m_preset == QueueTablePreset::FullScreen ? 20 : 18;
    m_view->verticalHeader()->setDefaultSectionSize(std::clamp(root.value(QStringLiteral("rowHeight")).toInt(defaultRowHeight), 18, 48));
    setArtworkFitMode(artworkFitModeFromString(root.value(QStringLiteral("artworkFitMode")).toString()), false);
    const QByteArray headerState = QByteArray::fromBase64(root.value(QStringLiteral("headerState")).toString().toLatin1());
    if (!headerState.isEmpty()) {
        m_view->horizontalHeader()->restoreState(headerState);
    }
    if (schemaVersion < kQueueTableSettingsSchemaVersion) {
        const int curVisual = m_view->horizontalHeader()->visualIndex(kCoverColumn);
        const int titleVisual = m_view->horizontalHeader()->visualIndex(1);
        const int targetVisual = titleVisual >= 0 ? titleVisual : 1;
        if (curVisual >= 0 && curVisual != targetVisual) {
            m_view->horizontalHeader()->moveSection(curVisual, targetVisual);
        }
    }
    m_columnLayout->applyPrioritiesJson(root);
    m_columnLayout->applyMinimumWidthsJson(root);
    m_columnLayout->applyDropOrderJson(root);
    m_columnLayout->applySavedWidthsJson(root);
    m_columnLayout->setUserVisibleColumns(visibleKeys);

    m_showPlayNextBadge = root.value(QStringLiteral("showPlayNextBadge")).toBool(true);
    static_cast<QueueTableModel *>(m_model)->setShowPlayNextBadge(m_showPlayNextBadge);
    m_showPlayNextTitleAccent = m_preset == QueueTablePreset::FullScreen
        && root.value(QStringLiteral("showPlayNextTitleAccent")).toBool(false);
    static_cast<QueueItemDelegate *>(m_itemDelegate)->setShowTitleAccent(m_showPlayNextTitleAccent);

    m_pendingRestoreRow = root.value(QStringLiteral("currentRow")).toInt(-1);
    m_restoreScrollPending = true;
    scheduleRestoreScrollToCurrentRow();
}

void QueueTable::resetViewSettings()
{
    const QSignalBlocker headerBlocker(m_view->horizontalHeader());
    m_restoreScrollPending = false;
    m_restoreScrollScheduled = false;
    m_pendingRestoreRow = -1;
    m_showPlayNextBadge = true;
    m_showPlayNextTitleAccent = false;
    static_cast<QueueTableModel *>(m_model)->setShowPlayNextBadge(m_showPlayNextBadge);
    static_cast<QueueItemDelegate *>(m_itemDelegate)->setShowTitleAccent(m_showPlayNextTitleAccent);
    setArtworkFitMode(ArtworkFitMode::Fit, false);
    setHeaderHeight(20);
    const int defaultRowHeight = m_preset == QueueTablePreset::FullScreen ? 20 : 18;
    m_view->verticalHeader()->setDefaultSectionSize(defaultRowHeight);
    applyPresetDefaults();
    m_view->viewport()->update();
    emit viewSettingsChanged();
}

QWidget *QueueTable::navigationWidget() const
{
    return m_view;
}

int QueueTable::rowCount() const
{
    return m_model->rowCount();
}

int QueueTable::currentRow() const
{
    return static_cast<QueueTableView *>(m_view)->currentNavigationRow();
}

void QueueTable::setCurrentRow(int row)
{
    setCurrentRow(row, 0);
}

void QueueTable::setCurrentRow(int row, int scrollDirection)
{
    static_cast<QueueTableView *>(m_view)->setCurrentNavigationRow(row, scrollDirection);
}

void QueueTable::moveCurrentRow(int delta)
{
    if (rowCount() == 0) {
        return;
    }
    const int row = currentRow() >= 0 ? currentRow() : 0;
    setCurrentRow(std::clamp(row + delta, 0, rowCount() - 1), delta);
}

void QueueTable::moveSelectedRows(int delta)
{
    if (delta == 0 || rowCount() == 0) {
        return;
    }
    const QVector<int> rows = selectedRowsForAction();
    if (rows.isEmpty()) {
        return;
    }
    const bool contiguous = rows.back() - rows.front() + 1 == rows.size();
    const int first = rows.front();
    const int last = rows.back();
    if (contiguous && ((delta < 0 && first == 0) || (delta > 0 && last >= rowCount() - 1))) {
        return;
    }
    const int destination = delta > 0
        ? std::min(rowCount(), last + 2)
        : std::max(0, first - 1);
    moveSelectedRowsTo(destination, delta);
}

void QueueTable::moveSelectedRowsTo(int destination, int direction)
{
    if (rowCount() == 0) {
        return;
    }
    const QVector<int> rows = selectedRowsForAction();
    if (rows.isEmpty()) {
        return;
    }
    destination = std::clamp(destination, 0, rowCount());
    int removedBefore = 0;
    for (int row : rows) {
        if (row < destination) {
            ++removedBefore;
        }
    }
    const int adjustedDestination = destination - removedBefore;
    bool alreadyInPlace = true;
    for (int i = 0; i < rows.size(); ++i) {
        if (rows.at(i) != adjustedDestination + i) {
            alreadyInPlace = false;
            break;
        }
    }
    if (alreadyInPlace) {
        return;
    }
    const int cursor = currentRow();
    int cursorIndex = static_cast<int>(rows.indexOf(cursor));
    if (cursorIndex < 0) {
        cursorIndex = 0;
    }
    m_movedRows = MovedRows{adjustedDestination, static_cast<int>(rows.size()),
                            adjustedDestination + cursorIndex, direction};
    emit rowsMoveRequested(rows, destination);
}

void QueueTable::moveSelectedRowsToTop()
{
    moveSelectedRowsTo(0, -1);
}

void QueueTable::moveSelectedRowsToBottom()
{
    moveSelectedRowsTo(rowCount(), +1);
}

void QueueTable::promoteSelectedRowsToPlayNext()
{
    if (m_store == nullptr || rowCount() <= 1) {
        return;
    }
    const int target = m_store->currentIndex() >= 0
        ? std::clamp(m_store->currentIndex() + 1, 0, rowCount())
        : 0;
    moveSelectedRowsTo(target, 0);
}

void QueueTable::cutSelectedRows()
{
    if (m_store == nullptr) {
        return;
    }
    const QVector<int> rows = selectedRowsForAction();
    if (rows.isEmpty()) {
        return;
    }
    QVector<Track> tracks;
    tracks.reserve(rows.size());
    for (int row : rows) {
        if (row >= 0 && row < m_store->tracks().size()) {
            tracks.push_back(m_store->tracks().at(row));
        }
    }
    if (tracks.isEmpty()) {
        return;
    }
    TrackClipboard::instance().setTracks(std::move(tracks), /*cut=*/true);
    emit rowsRemoveRequested(rows);
}

void QueueTable::copySelectedRows()
{
    if (m_store == nullptr) {
        return;
    }
    const QVector<int> rows = selectedRowsForAction();
    if (rows.isEmpty()) {
        return;
    }
    QVector<Track> tracks;
    tracks.reserve(rows.size());
    for (int row : rows) {
        if (row >= 0 && row < m_store->tracks().size()) {
            tracks.push_back(m_store->tracks().at(row));
        }
    }
    if (!tracks.isEmpty()) {
        TrackClipboard::instance().setTracks(std::move(tracks), /*cut=*/false);
    }
}

void QueueTable::pasteTracks()
{
    if (m_store == nullptr || TrackClipboard::instance().isEmpty()) {
        return;
    }
    const QVector<Track> tracks = TrackClipboard::instance().tracks();
    const int destination = currentRow() >= 0 ? currentRow() + 1 : rowCount();
    CoreCommand command;
    command.kind = CoreCommand::Kind::InsertTracksAt;
    command.destination = destination;
    command.tracks = tracks;
    emit queueCommandRequested(std::move(command));
}

void QueueTable::deduplicateQueue()
{
    if (m_store == nullptr || rowCount() <= 1) {
        return;
    }
    CoreCommand command;
    command.kind = CoreCommand::Kind::DeduplicateQueue;
    emit queueCommandRequested(std::move(command));
}

void QueueTable::undoQueueEdit()
{
    CoreCommand command;
    command.kind = CoreCommand::Kind::UndoQueueEdit;
    emit queueCommandRequested(std::move(command));
}

void QueueTable::redoQueueEdit()
{
    CoreCommand command;
    command.kind = CoreCommand::Kind::RedoQueueEdit;
    emit queueCommandRequested(std::move(command));
}

void QueueTable::activateCurrentRow()
{
    const int row = currentRow();
    if (row >= 0 && row < rowCount()) {
        emit trackActivated(row);
    }
}

void QueueTable::selectForDemo(const QString &query)
{
    if (m_store == nullptr) return;
    int row = Search::firstPanelMatchRow(m_store->searchDocuments(), query);
    if (row < 0) row = m_store->currentIndex();
    if (row < 0) row = m_pendingRestoreRow >= 0 ? m_pendingRestoreRow : std::max(0, currentRow());
    m_pendingRestoreRow = row;
    m_restoreScrollPending = true;
    setCurrentRow(row);
    scheduleRestoreScrollToCurrentRow();
}

void QueueTable::revealCurrentPlaying()
{
    const int row = m_store == nullptr ? -1 : m_store->currentIndex();
    if (row < 0 || row >= rowCount()) {
        return;
    }
    // scrollTo ignores an index in a hidden column, so center through the first
    // visible one.
    const QHeaderView *header = m_view->horizontalHeader();
    for (int visual = 0; visual < header->count(); ++visual) {
        const int column = header->logicalIndex(visual);
        if (!m_view->isColumnHidden(column)) {
            m_view->scrollTo(m_model->index(row, column), QAbstractItemView::PositionAtCenter);
            break;
        }
    }
    setCurrentRow(row);
}

void QueueTable::followCurrentPlaying()
{
    const int row = m_store == nullptr ? -1 : m_store->currentIndex();
    if (row >= 0 && row < rowCount()) {
        setCurrentRow(row);
    }
}

void QueueTable::setNavigationScrollPadding(int rows)
{
    static_cast<QueueTableView *>(m_view)->setNavigationScrollPadding(rows);
}

void QueueTable::setKeyBindingProfileName(const QString &name)
{
    m_keyBindingProfileName = name.isEmpty() ? defaultQueueKeyBindingProfileName() : name;
    applyKeyBindings();
}

void QueueTable::setKeyBindingOverrides(const KeyBindingOverrides &overrides)
{
    m_keyBindingOverrides = overrides;
    applyKeyBindings();
}

void QueueTable::applyKeyBindings()
{
    const ResolvedKeyBindings resolved =
        resolveKeyBindings(queueBindingMapForProfile(m_keyBindingProfileName), m_keyBindingOverrides);
    m_keyBindings = resolved.bindings;
    m_removedKeys = resolved.removedKeys;
    if (m_search != nullptr) {
        m_search->setCommandKeys(keysForAction(m_keyBindings, QString::fromLatin1(QueueAction::Escape)),
                                 keysForAction(m_keyBindings, QString::fromLatin1(QueueAction::SearchNext)),
                                 keysForAction(m_keyBindings, QString::fromLatin1(QueueAction::SearchPrevious)));
    }
}

bool QueueTable::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_view->viewport() && event->type() == QEvent::MouseButtonPress && m_store) {
        m_dragRevision = m_store->revision();
        m_dragRows.clear();
        for (int row = 0; row < m_store->tracks().size(); ++row) m_dragRows.append(m_store->rowRef(row));
    }

    if (watched == m_view && event->type() == QEvent::Show) {
        scheduleRestoreScrollToCurrentRow();
    }
    if ((watched == m_view || watched == m_view->viewport()) && event->type() == QEvent::KeyPress) {
        if (handleKeyPress(static_cast<QKeyEvent *>(event))) {
            return true;
        }
    }
    if (watched == m_view->viewport() && event->type() == QEvent::Wheel) {
        auto *wheel = static_cast<QWheelEvent *>(event);
        if (ui::applyCtrlWheelRowHeight(wheel, m_view->verticalHeader()->defaultSectionSize(), 18, 48,
                [this](int h) {
                    m_view->verticalHeader()->setDefaultSectionSize(h);
                    emit viewSettingsChanged();
                })) {
            return true;
        }
    }
    if (watched == m_view->viewport() && event->type() == QEvent::MouseMove) {
        auto *mouse = static_cast<QMouseEvent *>(event);
        const QModelIndex index = m_view->indexAt(mouse->pos());
        setHoveredRow(index.isValid() ? index.row() : -1);
    } else if (watched == m_view->viewport() && event->type() == QEvent::Leave) {
        setHoveredRow(-1);
    }
    return QWidget::eventFilter(watched, event);
}

void QueueTable::refreshTheme()
{
    if (m_view == nullptr) {
        return;
    }
    applyHeaderViewStyle(m_view->horizontalHeader(), kTableHeaderStyle, true);
    applyTableFrameStyle();
    applyLoadMoreFooterStyle();
    if (auto *view = qobject_cast<NavigableTableView *>(m_view)) {
        view->refreshTheme();
    }
    m_view->viewport()->update();
    m_view->horizontalHeader()->viewport()->update();
}

void QueueTable::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (event->type() == QEvent::PaletteChange
        || event->type() == QEvent::ApplicationPaletteChange
        || event->type() == QEvent::StyleChange
        || event->type() == QEvent::ThemeChange
        || event->type() == QEvent::FontChange) {
        refreshTheme();
        if (event->type() != QEvent::FontChange) {
            QTimer::singleShot(0, this, [this]() {
                refreshTheme();
            });
        }
    }
}

void QueueTable::applyTableFrameStyle()
{
    if (m_view == nullptr) {
        return;
    }

    if (auto *view = qobject_cast<NavigableTableView *>(m_view)) {
        view->setPanelBorders(m_tableBorders);
    }
}

void QueueTable::showHeaderMenu(const QPoint &pos)
{
    QMenu menu(this);
    QSet<QString> visibleKeys = m_columnLayout->userVisibleColumns();
    for (const ColumnSpec &spec : columns) {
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
    appendArtworkFitModeMenu(menu, artworkFitMode(), [this](ArtworkFitMode mode) {
        setArtworkFitMode(mode, true);
    });

    QMenu *priorityMenu = menu.addMenu(QStringLiteral("Responsive priority"));
    for (const ColumnSpec &spec : columns) {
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
        ResponsiveColumnOptionsDialog dialog(m_columnLayout, responsiveColumnOptions(), this);
        dialog.exec();
    });

    QAction *badgeAction = menu.addAction(QStringLiteral("Show play-next badge in # column"));
    badgeAction->setCheckable(true);
    badgeAction->setChecked(m_showPlayNextBadge);
    connect(badgeAction, &QAction::toggled, this, [this](bool checked) {
        m_showPlayNextBadge = checked;
        static_cast<QueueTableModel *>(m_model)->setShowPlayNextBadge(checked);
        emit viewSettingsChanged();
    });

    if (m_preset == QueueTablePreset::FullScreen) {
        QAction *accentAction = menu.addAction(QStringLiteral("Show play-next ordinal in title"));
        accentAction->setCheckable(true);
        accentAction->setChecked(m_showPlayNextTitleAccent);
        connect(accentAction, &QAction::toggled, this, [this](bool checked) {
            m_showPlayNextTitleAccent = checked;
            static_cast<QueueItemDelegate *>(m_itemDelegate)->setShowTitleAccent(checked);
            m_view->viewport()->update();
            emit viewSettingsChanged();
        });
    }

    menu.addSeparator();
    QAction *resetLayout = menu.addAction(QStringLiteral("Reset table layout to defaults"));
    connect(resetLayout, &QAction::triggered, this, &QueueTable::resetViewSettings);

    menu.exec(m_view->horizontalHeader()->mapToGlobal(pos));
}

void QueueTable::showQueueMenu(const QPoint &pos)
{
    if (m_store == nullptr) {
        return;
    }
    const int row = m_view->rowAt(pos.y());
    if (row < 0 || row >= m_store->tracks().size()) {
        QMenu menu(this);
        appendQueueWideActions(menu);
        menu.exec(m_view->viewport()->mapToGlobal(pos));
        return;
    }
    if (!m_view->selectionModel()->isRowSelected(row, QModelIndex())) {
        m_view->selectRow(row);
    }

    const Track track = m_store->tracks().at(row);
    const QVector<int> actionRows = selectedRowsForAction();
    const RowRef actionRow = m_store->rowRef(row);
    QVector<RowRef> actionRefs;
    for (const int selected : actionRows) actionRefs.append(m_store->rowRef(selected));
    QVector<Track> actionTracks;
    actionTracks.reserve(actionRows.size());
    for (int selectedRow : actionRows) {
        if (selectedRow >= 0 && selectedRow < m_store->tracks().size()) {
            const Track candidate = m_store->tracks().at(selectedRow);
            if (!candidate.path.isEmpty()) {
                actionTracks.push_back(candidate);
            }
        }
    }
    QMenu menu(this);
    const auto allFlagged = [this, &actionTracks](const QString &flag) -> std::optional<bool> {
        if (actionTracks.isEmpty() || !m_trackFlagResolver) {
            return std::nullopt;
        }
        bool allTrue = true;
        for (const Track &candidate : actionTracks) {
            if (candidate.path.isEmpty()) {
                return std::nullopt;
            }
            const std::optional<bool> value = m_trackFlagResolver(candidate, flag);
            if (!value.has_value()) {
                return std::nullopt;
            }
            allTrue = allTrue && *value;
        }
        return allTrue;
    };
    const auto setFlagForTracks = [this, actionTracks](const QString &flag, bool on) {
        for (const Track &candidate : actionTracks) {
            if (!candidate.path.isEmpty()) {
                emit trackFlagChanged(candidate, flag, on);
            }
        }
    };
    QAction *play = menu.addAction(QStringLiteral("Play"));
    connect(play, &QAction::triggered, this, [this, actionRow] {
        CoreCommand command; command.kind = CoreCommand::Kind::PlayAt; command.row = actionRow; command.explicitJump = true;
        emit queueCommandRequested(command);
    });

    TrackMenuSections::Callbacks callbacks;
    callbacks.addToPlaylist = [this, actionTracks]() {
        if (!actionTracks.isEmpty()) {
            emit addToPlaylistRequested(actionTracks);
        }
    };
    callbacks.startRadio = [this, actionTracks]() { emit startRadioRequested(actionTracks); };
    if (m_radioActive) {
        callbacks.refreshRadioPicksBelow = [this, actionRow] {
            CoreCommand command; command.kind = CoreCommand::Kind::RefreshRadioPicks; command.row = actionRow;
            emit queueCommandRequested(command);
        };
    }
    callbacks.setNeverRadio = [setFlagForTracks](bool on) { setFlagForTracks(QStringLiteral("never_radio"), on); };
    callbacks.setNoLearn = [setFlagForTracks](bool on) { setFlagForTracks(QStringLiteral("no_learn"), on); };
    const bool isExtTrack = track.hasServiceSource();
    if (!isExtTrack) {
        callbacks.findInLibrary = [this, track]() { emit trackLibraryRequested(track); };
        callbacks.openContainingDirectory = [this, track]() { emit findFileRequested(track); };
    }
    callbacks.copyPath = [actionTracks, routing = m_serviceRouting]() {
        QStringList lines;
        lines.reserve(actionTracks.size());
        for (const Track &t : actionTracks) {
            std::optional<MediaRef> ref;
            if (routing && t.hasServiceSource()) {
                const auto route = routing->routeTrack(t, ServiceRoutingTable::TrackUse::ExtensionAction);
                if (route.status == ServiceRouteResult::Status::Routed) ref = MediaRef::fromUri(route.uri);
            }
            if (!ref) ref = MediaRef::fromUri(t.path);
            if (ref) {
                if (ref->extensionId == QLatin1String("org.muzaiten.ytm") && !ref->item.isEmpty()) {
                    lines.append(QStringLiteral("https://music.youtube.com/watch?v=%1").arg(ref->item));
                    continue;
                }
            }
            if (!t.path.isEmpty()) lines.append(t.path);
        }
        QGuiApplication::clipboard()->setText(lines.join(QLatin1Char('\n')));
    };
    callbacks.properties = [this, track]() { emit propertiesRequested(track); };
    TrackMenuSections::State state;
    state.trackCount = std::max(1, static_cast<int>(actionTracks.size()));
    state.neverRadioChecked = allFlagged(QStringLiteral("never_radio"));
    state.noLearnChecked = allFlagged(QStringLiteral("no_learn"));
    state.refreshRadioPicksBelowEnabled = row >= m_store->currentIndex();
    TrackMenuSections::appendTrackSections(menu, callbacks, state);

    if (actionRows.size() == 1) {
        if (isExtTrack) {
            QString routedExtId;
            if (m_serviceRouting) {
                const auto route = m_serviceRouting->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
                if (route.status == ServiceRouteResult::Status::Routed) routedExtId = route.extensionId;
            } else if (const auto ref = MediaRef::fromUri(track.path)) {
                routedExtId = ref->extensionId;
            }
            if (!routedExtId.isEmpty()) {
                const bool hasAlbum = !track.extensionAlbumKey.isEmpty();
                const bool hasArtist = !track.extensionArtistKey.isEmpty();
                if (hasAlbum || hasArtist) {
                    if (!menu.actions().isEmpty() && !menu.actions().last()->isSeparator()) {
                        menu.addSeparator();
                    }
                    if (hasAlbum) {
                        QAction *goAlbum = menu.addAction(QStringLiteral("Go to album"));
                        connect(goAlbum, &QAction::triggered, this,
                                [this, track] {
                            emit openExtensionAlbumRequested(track);
                        });
                    }
                    if (hasArtist) {
                        QAction *goArtist = menu.addAction(QStringLiteral("Go to artist"));
                        connect(goArtist, &QAction::triggered, this,
                                [this, track] {
                            emit openExtensionArtistRequested(track);
                        });
                    }
                }
            }
        }
        emit personalMenuRequested(menu, track);
    }

    if (!m_extensionRadioProviders.isEmpty()) {
        if (!menu.actions().isEmpty() && !menu.actions().last()->isSeparator()) {
            menu.addSeparator();
        }
        if (m_extensionRadioProviders.size() == 1) {
            const auto &[extId, extName] = m_extensionRadioProviders.first();
            QString safeName = extName;
            safeName.replace(QLatin1Char('&'), QStringLiteral("&&"));
            QAction *extRadio = menu.addAction(QStringLiteral("Start %1 Radio").arg(safeName));
            connect(extRadio, &QAction::triggered, this, [this, extId, track]() {
                emit startExtensionRadioRequested(extId, track);
            });
        } else {
            QMenu *radioMenu = menu.addMenu(QStringLiteral("Start Extension Radio"));
            for (const auto &[extId, extName] : m_extensionRadioProviders) {
                QString safeName = extName;
                safeName.replace(QLatin1Char('&'), QStringLiteral("&&"));
                QAction *extRadio = radioMenu->addAction(safeName);
                connect(extRadio, &QAction::triggered, this, [this, extId, track]() {
                    emit startExtensionRadioRequested(extId, track);
                });
            }
        }
    }

    if (track.missing) {
        QVector<int> missingRows;
        missingRows.reserve(actionRows.size());
        for (int selectedRow : actionRows) {
            if (m_store != nullptr && selectedRow >= 0 && selectedRow < m_store->tracks().size()
                && m_store->tracks().at(selectedRow).missing) {
                missingRows.push_back(selectedRow);
            }
        }
        menu.addSeparator();
        QAction *removeMissing = menu.addAction(QStringLiteral("Remove missing track from queue"));
        removeMissing->setEnabled(!missingRows.isEmpty());
        QVector<RowRef> missingRefs;
        for (const int selected : missingRows) missingRefs.append(m_store->rowRef(selected));
        connect(removeMissing, &QAction::triggered, this, [this, missingRefs, actionRow] {
            CoreCommand command; command.kind = CoreCommand::Kind::RemoveRows; command.rows = missingRefs; command.row = actionRow;
            emit queueCommandRequested(command);
        });
        QAction *removeAllMissing = menu.addAction(QStringLiteral("Remove all missing tracks from library"));
        connect(removeAllMissing, &QAction::triggered, this, [this]() {
            emit removeAllMissingTracksRequested();
        });
    }
    if (!menu.actions().isEmpty() && !menu.actions().last()->isSeparator()) {
        menu.addSeparator();
    }
    QAction *moveTop = menu.addAction(QStringLiteral("Move to top"));
    moveTop->setEnabled(rowCount() > 1);
    connect(moveTop, &QAction::triggered, this, &QueueTable::moveSelectedRowsToTop);
    QAction *moveBottom = menu.addAction(QStringLiteral("Move to bottom"));
    moveBottom->setEnabled(rowCount() > 1);
    connect(moveBottom, &QAction::triggered, this, &QueueTable::moveSelectedRowsToBottom);
    QAction *promoteNext = menu.addAction(QStringLiteral("Move after playing"));
    promoteNext->setEnabled(rowCount() > 1 && m_store->currentIndex() >= 0);
    connect(promoteNext, &QAction::triggered, this, &QueueTable::promoteSelectedRowsToPlayNext);
    menu.addSeparator();
    QAction *cutAction = menu.addAction(QStringLiteral("Cut"));
    connect(cutAction, &QAction::triggered, this, &QueueTable::cutSelectedRows);
    QAction *copyAction = menu.addAction(QStringLiteral("Copy"));
    connect(copyAction, &QAction::triggered, this, &QueueTable::copySelectedRows);
    QAction *pasteAction = menu.addAction(QStringLiteral("Paste"));
    pasteAction->setEnabled(!TrackClipboard::instance().isEmpty());
    connect(pasteAction, &QAction::triggered, this, &QueueTable::pasteTracks);
    menu.addSeparator();
    QAction *removeSelected = menu.addAction(QStringLiteral("Remove selected"));
    connect(removeSelected, &QAction::triggered, this, [this, actionRefs, actionRow] {
        CoreCommand command; command.kind = CoreCommand::Kind::RemoveRows; command.rows = actionRefs; command.row = actionRow;
        emit queueCommandRequested(command);
    });

    appendQueueWideActions(menu);

    menu.exec(m_view->viewport()->mapToGlobal(pos));
}

void QueueTable::appendQueueWideActions(QMenu &menu)
{
    if (m_store == nullptr) {
        return;
    }

    if (!TrackClipboard::instance().isEmpty() && menu.actions().isEmpty()) {
        QAction *pasteAction = menu.addAction(QStringLiteral("Paste tracks"));
        connect(pasteAction, &QAction::triggered, this, &QueueTable::pasteTracks);
    }
    if (m_store->canUndoEdit() || m_store->canRedoEdit()) {
        if (!menu.actions().isEmpty() && !menu.actions().last()->isSeparator()) {
            menu.addSeparator();
        }
        if (m_store->canUndoEdit()) {
            QAction *undoAction = menu.addAction(QStringLiteral("Undo queue edit"));
            connect(undoAction, &QAction::triggered, this, &QueueTable::undoQueueEdit);
        }
        if (m_store->canRedoEdit()) {
            QAction *redoAction = menu.addAction(QStringLiteral("Redo queue edit"));
            connect(redoAction, &QAction::triggered, this, &QueueTable::redoQueueEdit);
        }
    }
    if (rowCount() > 1) {
        if (!menu.actions().isEmpty() && !menu.actions().last()->isSeparator()) {
            menu.addSeparator();
        }
        QAction *dedupeAction = menu.addAction(QStringLiteral("Remove duplicates"));
        connect(dedupeAction, &QAction::triggered, this, &QueueTable::deduplicateQueue);
    }

    QAction *clearPlayNext = menu.addAction(QStringLiteral("Clear play next priority"));
    clearPlayNext->setEnabled(m_store->playNextEnd() > m_store->playNextBegin() && m_store->playNextBegin() >= 0);
    connect(clearPlayNext, &QAction::triggered, this, [this]() {
        emit clearPlayNextPriorityRequested();
    });
    QAction *clearQueue = menu.addAction(QStringLiteral("Clear queue"));
    connect(clearQueue, &QAction::triggered, this, [this]() {
        emit clearRequested();
    });

    menu.addSeparator();
    QAction *saveQueue = menu.addAction(QStringLiteral("Save queue as…"));
    connect(saveQueue, &QAction::triggered, this, [this]() {
        emit saveQueueAsRequested();
    });
    QAction *restorePrevious = menu.addAction(QStringLiteral("Restore saved queue…"));
    connect(restorePrevious, &QAction::triggered, this, [this]() {
        emit restorePreviousQueueRequested();
    });
    if (m_queueIsPlaylistSourced) {
        menu.setToolTipsVisible(true);
        QAction *unlink = menu.addAction(QStringLiteral("Detach queue from playlist"));
        unlink->setToolTip(QStringLiteral("Stop mirroring edits back to the playlist; keep these tracks as a standalone queue."));
        connect(unlink, &QAction::triggered, this, [this]() {
            emit unlinkFromPlaylistRequested();
        });
    }
}

bool QueueTable::handleKeyPress(QKeyEvent *event)
{
    if (m_preset != QueueTablePreset::FullScreen) {
        return false;
    }

    const QKeySequence pressed = keySequenceForEvent(event);
    if (m_removedKeys.contains(pressed)) {
        // A preset key the user unassigned does nothing, not even the table's
        // own navigation.
        return true;
    }
    const QString action = m_keyBindings.value(pressed);
    if (action.isEmpty()) {
        return false;
    }

    if (action == QString::fromLatin1(QueueAction::MoveDown)) {
        moveCurrentRow(+1);
    } else if (action == QString::fromLatin1(QueueAction::MoveUp)) {
        moveCurrentRow(-1);
    } else if (action == QString::fromLatin1(QueueAction::PageDown)) {
        setCurrentRow(std::min(rowCount() - 1, std::max(0, currentRow()) + pageStepRows()), +1);
    } else if (action == QString::fromLatin1(QueueAction::PageUp)) {
        setCurrentRow(std::max(0, std::max(0, currentRow()) - pageStepRows()), -1);
    } else if (action == QString::fromLatin1(QueueAction::MoveItemDown)) {
        moveSelectedRows(+1);
    } else if (action == QString::fromLatin1(QueueAction::MoveItemUp)) {
        moveSelectedRows(-1);
    } else if (action == QString::fromLatin1(QueueAction::MoveItemTop)) {
        moveSelectedRowsToTop();
    } else if (action == QString::fromLatin1(QueueAction::MoveItemBottom)) {
        moveSelectedRowsToBottom();
    } else if (action == QString::fromLatin1(QueueAction::PromoteToPlayNext)) {
        promoteSelectedRowsToPlayNext();
    } else if (action == QString::fromLatin1(QueueAction::CutSelected)) {
        cutSelectedRows();
    } else if (action == QString::fromLatin1(QueueAction::CopySelected)) {
        copySelectedRows();
    } else if (action == QString::fromLatin1(QueueAction::PasteTracks)) {
        pasteTracks();
    } else if (action == QString::fromLatin1(QueueAction::DeduplicateQueue)) {
        deduplicateQueue();
    } else if (action == QString::fromLatin1(QueueAction::UndoEdit)) {
        undoQueueEdit();
    } else if (action == QString::fromLatin1(QueueAction::RedoEdit)) {
        redoQueueEdit();
    } else if (action == QString::fromLatin1(QueueAction::PlaySelected)) {
        activateCurrentRow();
    } else if (action == QString::fromLatin1(QueueAction::RemoveSelected)) {
        emit rowsRemoveRequested(selectedRowsForAction());
    } else if (action == QString::fromLatin1(QueueAction::ClearQueue)) {
        emit clearRequested();
    } else if (action == QString::fromLatin1(QueueAction::ClearPlayNext)) {
        emit clearPlayNextPriorityRequested();
    } else if (action == QString::fromLatin1(QueueAction::FindFile)) {
        const Track track = currentTrackForAction();
        if (!track.path.isEmpty()) {
            emit findFileRequested(track);
        }
    } else if (action == QString::fromLatin1(QueueAction::FindLibrary)) {
        const Track track = currentTrackForAction();
        if (!track.path.isEmpty()) {
            emit trackLibraryRequested(track);
        }
    } else if (action == QString::fromLatin1(QueueAction::AddToPlaylist)) {
        const QVector<int> rows = selectedRowsForAction();
        QVector<Track> tracks;
        tracks.reserve(rows.size());
        for (int r : rows) {
            if (m_store != nullptr && r >= 0 && r < m_store->tracks().size()) {
                tracks.push_back(m_store->tracks().at(r));
            }
        }
        if (!tracks.isEmpty()) { emit addToPlaylistRequested(tracks); }
    } else if (action == QString::fromLatin1(QueueAction::JumpPlaying)) {
        revealCurrentPlaying();
    } else if (action == QString::fromLatin1(QueueAction::Search)) {
        if (m_search != nullptr) m_search->open();
    } else if (action == QString::fromLatin1(QueueAction::SearchNext)) {
        if (m_search != nullptr) m_search->cycle(+1);
    } else if (action == QString::fromLatin1(QueueAction::SearchPrevious)) {
        if (m_search != nullptr) m_search->cycle(-1);
    } else if (action == QString::fromLatin1(QueueAction::Escape)) {
        if (m_search != nullptr) m_search->escape();
    } else {
        return false;
    }
    return true;
}


int QueueTable::pageStepRows() const
{
    const int rowHeight = std::max(1, m_view->verticalHeader()->defaultSectionSize());
    return std::max(1, m_view->viewport()->height() / rowHeight - 1);
}

QVector<int> QueueTable::selectedRowsForAction() const
{
    QVector<int> rows;
    if (m_view->selectionModel() != nullptr) {
        const QModelIndexList selected = m_view->selectionModel()->selectedRows();
        rows.reserve(selected.size());
        for (const QModelIndex &index : selected) {
            rows.push_back(index.row());
        }
    }
    if (rows.isEmpty() && currentRow() >= 0) {
        rows.push_back(currentRow());
    }
    std::sort(rows.begin(), rows.end());
    rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
    return rows;
}

Track QueueTable::currentTrackForAction() const
{
    const int row = currentRow();
    if (m_store == nullptr || row < 0 || row >= m_store->tracks().size()) {
        return {};
    }
    return m_store->tracks().at(row);
}

void QueueTable::scheduleRestoreScrollToCurrentRow()
{
    if (!m_restoreScrollPending || m_restoreScrollScheduled) {
        return;
    }
    m_restoreScrollScheduled = true;
    QTimer::singleShot(0, this, &QueueTable::restoreScrollToCurrentRowOnce);
}

void QueueTable::restoreScrollToCurrentRowOnce()
{
    m_restoreScrollScheduled = false;
    if (!m_restoreScrollPending) {
        return;
    }
    if (m_model == nullptr || m_view == nullptr || m_model->rowCount() <= 0) {
        m_restoreScrollPending = false;
        m_pendingRestoreRow = -1;
        return;
    }
    if (m_preset == QueueTablePreset::FullScreen && !m_view->isVisible()) {
        return;
    }
    if (m_view->viewport()->height() <= 0) {
        return;
    }

    int row = m_pendingRestoreRow;
    if (row < 0) {
        row = currentRow();
    }
    if (row < 0 && m_store != nullptr) {
        row = m_store->currentIndex();
    }
    if (row < 0) {
        row = 0;
    }
    row = std::clamp(row, 0, m_model->rowCount() - 1);

    const int rowHeightPx = std::max(1, m_view->rowHeight(row));
    const int visibleRows = std::max(1, m_view->viewport()->height() / rowHeightPx);
    if (row >= visibleRows && m_view->verticalScrollBar()->maximum() == 0) {
        return;
    }

    setCurrentRow(row);
    m_restoreScrollPending = false;
    m_pendingRestoreRow = -1;
}

void QueueTable::setHoveredRow(int row)
{
    if (m_hoveredRow == row) {
        return;
    }

    const int previous = m_hoveredRow;
    m_hoveredRow = row;
    static_cast<QueueItemDelegate *>(m_itemDelegate)->setHoveredRow(row);
    m_ratingDelegate->setHoveredRow(row);
    if (previous >= 0) {
        m_model->setData(m_model->index(previous, 2), StarRating::unset, HoverRatingRole);
        const QRect rect = m_view->visualRect(m_model->index(previous, 0));
        m_view->viewport()->update(QRect(0, rect.top(), m_view->viewport()->width(), rect.height()));
    }
    if (row >= 0) {
        const QRect rect = m_view->visualRect(m_model->index(row, 0));
        m_view->viewport()->update(QRect(0, rect.top(), m_view->viewport()->width(), rect.height()));
    }
}

void QueueTable::updateHoverFromCursor()
{
    const QPoint pos = m_view->viewport()->mapFromGlobal(QCursor::pos());
    if (!m_view->viewport()->rect().contains(pos)) {
        setHoveredRow(-1);
        return;
    }
    const QModelIndex index = m_view->indexAt(pos);
    setHoveredRow(index.isValid() ? index.row() : -1);
}

void QueueTable::applyPresetDefaults()
{
    const QVector<int> visible = defaultVisibleColumnsForPreset(m_preset);
    for (int visual = 0; visual < visible.size(); ++visual) {
        m_view->horizontalHeader()->moveSection(m_view->horizontalHeader()->visualIndex(visible.at(visual)), visual);
    }
    m_columnLayout->resetToDefaults();
    m_columnLayout->setUserVisibleColumns(defaultVisibleKeysForPreset(m_preset));
}

void QueueTable::setHeaderHeight(int height)
{
    m_view->horizontalHeader()->setFixedHeight(std::clamp(height, 18, 40));
}
