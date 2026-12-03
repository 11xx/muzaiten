#include "ui/CatalogueTrackTable.h"

#include "ui/HeaderLabelStyle.h"
#include "ui/NeighborColumnResizer.h"
#include "ui/OverlayScrollBar.h"
#include "ui/ResponsiveColumnLayout.h"
#include "ui/ResponsiveColumnOptionsDialog.h"
#include "ui/RowHeightWheel.h"
#include "ui/SmoothScroller.h"
#include "ui/StarRatingDelegate.h"

#include <QAbstractTableModel>
#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QCursor>
#include <QHash>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMenu>
#include <QMouseEvent>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QTimer>
#include <QWheelEvent>

#include <algorithm>
#include <utility>

namespace {

constexpr int kSettingsSchemaVersion = 2;

constexpr HeaderViewStyle kTableHeaderStyle{
    HeaderLabelStyle{QFont::Normal, true, HeaderLabelTone::Muted, 0.20},
    false,
};

enum CatalogueCol {
    ColPosition = 0,
    ColCover = 1,
    ColTitle = 2,
    ColArtist = 3,
    ColAlbum = 4,
    ColDate = 5,
    ColRating = 6,
    ColDuration = 7,
};

enum CatalogueRoles {
    RatingRole = Qt::UserRole,
    HoverRatingRole = Qt::UserRole + 2,
};

struct ColumnSpec {
    const char *key;
    const char *label;
    int index;
    int preferredWidth;
    int minWidth;
    ResponsiveColumnPriority priority;
    bool absorber = false;
};

constexpr ColumnSpec kColumns[] = {
    {"position", "#",        ColPosition,  40,  28, ResponsiveColumnPriority::HideEarly, false},
    {"cover",    "Art",      ColCover,     44,  20, ResponsiveColumnPriority::Normal,    false},
    {"title",    "Title",    ColTitle,    320, 140, ResponsiveColumnPriority::Keep,      true},
    {"artist",   "Artist",   ColArtist,   200,  90, ResponsiveColumnPriority::Normal,    false},
    {"album",    "Album",    ColAlbum,    180,  80, ResponsiveColumnPriority::HideEarly, false},
    {"date",     "Date",     ColDate,      96,  60, ResponsiveColumnPriority::HideEarly, false},
    {"rating",   "Rating",   ColRating,    96,  56, ResponsiveColumnPriority::HideEarly, false},
    {"duration", "Duration", ColDuration,  64,  44, ResponsiveColumnPriority::Normal,    false},
};

const ColumnSpec *specForColumn(int column)
{
    for (const ColumnSpec &spec : kColumns) {
        if (spec.index == column) return &spec;
    }
    return nullptr;
}

int minWidthForColumn(int column)
{
    if (const ColumnSpec *spec = specForColumn(column)) return spec->minWidth;
    return 28;
}

QVector<ResponsiveColumnSpec> catalogueResponsiveSpecs()
{
    // Drop order: date, album, rating, position, duration, cover, artist, title.
    constexpr int order[] = {ColDate, ColAlbum, ColRating, ColPosition, ColDuration, ColCover, ColArtist, ColTitle};
    QVector<ResponsiveColumnSpec> specs;
    for (int col : order) {
        if (const ColumnSpec *spec = specForColumn(col)) {
            specs.push_back({
                spec->index,
                QString::fromLatin1(spec->key),
                spec->preferredWidth,
                spec->minWidth,
                spec->priority,
                spec->absorber,
            });
        }
    }
    return specs;
}

QSet<QString> defaultVisibleKeys(bool showPosition, bool showAlbum)
{
    QSet<QString> keys{
        QStringLiteral("cover"),
        QStringLiteral("title"),
        QStringLiteral("artist"),
        QStringLiteral("date"),
        QStringLiteral("rating"),
        QStringLiteral("duration"),
    };
    if (showPosition) keys.insert(QStringLiteral("position"));
    if (showAlbum) keys.insert(QStringLiteral("album"));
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
    for (const ColumnSpec &spec : kColumns) {
        options.push_back({QString::fromLatin1(spec.key), QString::fromLatin1(spec.label)});
    }
    return options;
}

void applyDefaultColumnOrder(QHeaderView *header)
{
    if (!header) return;
    for (int visual = 0; visual < static_cast<int>(std::size(kColumns)); ++visual) {
        const int currentVisual = header->visualIndex(visual);
        if (currentVisual >= 0 && currentVisual != visual) {
            header->moveSection(currentVisual, visual);
        }
    }
}

int effectivePosition(const CatalogueTrackRow &row, int fallbackRow)
{
    if (row.displayPosition > 0) return row.displayPosition;
    if (row.sourceIndex >= 0) return row.sourceIndex + 1;
    return fallbackRow + 1;
}

class CatalogueTrackModel final : public QAbstractTableModel {
public:
    explicit CatalogueTrackModel(QObject *parent = nullptr)
        : QAbstractTableModel(parent)
    {
    }

    int rowCount(const QModelIndex &parent = {}) const override
    {
        return parent.isValid() ? 0 : static_cast<int>(m_rows.size());
    }

    int columnCount(const QModelIndex &parent = {}) const override
    {
        return parent.isValid() ? 0 : static_cast<int>(std::size(kColumns));
    }

    QVariant headerData(int section, Qt::Orientation orientation, int role) const override
    {
        if (orientation != Qt::Horizontal) return {};
        if (const QVariant styleData = headerLabelStyleData(role, kTableHeaderStyle.labels); styleData.isValid()) {
            return styleData;
        }
        if (role == Qt::TextAlignmentRole) {
            if (section == ColPosition || section == ColDuration) {
                return QVariant::fromValue(Qt::Alignment(Qt::AlignRight | Qt::AlignVCenter));
            }
            if (section == ColCover) {
                return QVariant::fromValue(Qt::Alignment(Qt::AlignCenter));
            }
            return QVariant::fromValue(Qt::Alignment(Qt::AlignLeft | Qt::AlignVCenter));
        }
        if (role != Qt::DisplayRole) return {};
        if (const ColumnSpec *spec = specForColumn(section)) {
            return QString::fromLatin1(spec->label);
        }
        return {};
    }

    QVariant data(const QModelIndex &index, int role) const override
    {
        if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size()) return {};
        const CatalogueTrackRow &row = m_rows.at(index.row());

        if (role == TrackTableRoles::SubRowsRole && !row.subRows.isEmpty()) {
            return QVariant::fromValue(row.subRows);
        }
        if (role == TrackTableRoles::CoverArtRole && index.column() == ColCover) {
            return QVariant::fromValue(row.cover);
        }
        if (role == TrackTableRoles::TitleEmphasisRole && index.column() == ColTitle) {
            return true;
        }
        if (role == TrackTableRoles::MutedTextRole
            && (index.column() == ColPosition || index.column() == ColArtist
                || index.column() == ColAlbum || index.column() == ColDate || index.column() == ColDuration)) {
            return true;
        }
        if (index.column() == ColRating) {
            if (role == RatingRole || role == Qt::EditRole) {
                return row.rating0To100;
            }
            if (role == HoverRatingRole) {
                return m_hoverRatings.value(index.row(), StarRating::unset);
            }
            if (role == Qt::ToolTipRole && row.rating0To100 >= 0) {
                return StarRating::exactText(row.rating0To100);
            }
        }
        if (role == Qt::TextAlignmentRole) {
            if (index.column() == ColPosition || index.column() == ColDuration) {
                return QVariant::fromValue(Qt::Alignment(Qt::AlignRight | Qt::AlignVCenter));
            }
            if (index.column() == ColCover) {
                return QVariant::fromValue(Qt::Alignment(Qt::AlignCenter));
            }
            return QVariant::fromValue(Qt::Alignment(Qt::AlignLeft | Qt::AlignVCenter));
        }
        if (role != Qt::DisplayRole) return {};

        switch (index.column()) {
        case ColPosition: return QString::number(effectivePosition(row, index.row()));
        case ColCover:    return QString();
        case ColTitle:    return row.title;
        case ColArtist:   return row.artist;
        case ColAlbum:    return row.album;
        case ColDate:     return row.date;
        case ColRating:   return {};
        case ColDuration: return row.duration;
        default:          return {};
        }
    }

    bool setData(const QModelIndex &index, const QVariant &value, int role) override
    {
        if (!index.isValid() || role != HoverRatingRole || index.column() != ColRating
            || index.row() < 0 || index.row() >= m_hoverRatings.size()) {
            return false;
        }
        m_hoverRatings[index.row()] = value.toInt();
        emit dataChanged(index, index, {HoverRatingRole});
        return true;
    }

    Qt::ItemFlags flags(const QModelIndex &index) const override
    {
        return index.isValid() ? (Qt::ItemIsEnabled | Qt::ItemIsSelectable) : Qt::NoItemFlags;
    }

    void sort(int column, Qt::SortOrder order = Qt::AscendingOrder) override
    {
        if (column == ColCover || column < 0 || column >= columnCount()) return;
        m_sortColumn = column;
        m_sortOrder = order;
        if (m_rows.size() <= 1) return;

        beginResetModel();
        applySortLocked();
        rebuildSourceLookup();
        m_hoverRatings.fill(StarRating::unset, m_rows.size());
        endResetModel();
    }

    void setRows(const QVector<CatalogueTrackRow> &rows)
    {
        beginResetModel();
        m_rows = rows;
        for (int i = 0; i < m_rows.size(); ++i) {
            if (m_rows[i].displayPosition <= 0) {
                m_rows[i].displayPosition = m_rows[i].sourceIndex >= 0 ? (m_rows[i].sourceIndex + 1) : (i + 1);
            }
        }
        if (m_sortColumn != ColPosition || m_sortOrder != Qt::AscendingOrder) {
            applySortLocked();
        }
        rebuildSourceLookup();
        m_hoverRatings.fill(StarRating::unset, m_rows.size());
        endResetModel();
    }

    void appendRows(const QVector<CatalogueTrackRow> &rows)
    {
        if (rows.isEmpty()) return;
        QVector<CatalogueTrackRow> prepared = rows;
        const int basePos = static_cast<int>(m_rows.size());
        for (int i = 0; i < prepared.size(); ++i) {
            if (prepared[i].displayPosition <= 0) {
                prepared[i].displayPosition = prepared[i].sourceIndex >= 0
                    ? (prepared[i].sourceIndex + 1)
                    : (basePos + i + 1);
            }
        }
        if (m_sortColumn == ColPosition && m_sortOrder == Qt::AscendingOrder) {
            const int first = static_cast<int>(m_rows.size());
            const int last = first + static_cast<int>(prepared.size()) - 1;
            beginInsertRows({}, first, last);
            m_rows.append(prepared);
            m_hoverRatings.resize(m_rows.size());
            for (int r = first; r <= last; ++r) {
                m_hoverRatings[r] = StarRating::unset;
                if (m_rows.at(r).sourceIndex >= 0) {
                    m_sourceIndexToRow.insert(m_rows.at(r).sourceIndex, r);
                }
            }
            endInsertRows();
            return;
        }
        beginResetModel();
        m_rows.append(prepared);
        applySortLocked();
        rebuildSourceLookup();
        m_hoverRatings.fill(StarRating::unset, m_rows.size());
        endResetModel();
    }

    void clearRows()
    {
        if (m_rows.isEmpty()) return;
        beginResetModel();
        m_rows.clear();
        m_hoverRatings.clear();
        m_sourceIndexToRow.clear();
        endResetModel();
    }

    void setCover(int row, const QPixmap &pixmap)
    {
        if (row < 0 || row >= m_rows.size()) return;
        m_rows[row].cover = pixmap;
        const QModelIndex idx = index(row, ColCover);
        emit dataChanged(idx, idx, {TrackTableRoles::CoverArtRole});
    }

    void setCoverBySourceIndex(int sourceIndex, const QPixmap &pixmap)
    {
        const auto it = m_sourceIndexToRow.constFind(sourceIndex);
        if (it != m_sourceIndexToRow.cend()) {
            setCover(it.value(), pixmap);
        } else if (sourceIndex >= 0 && sourceIndex < m_rows.size() && m_rows.at(sourceIndex).sourceIndex < 0) {
            setCover(sourceIndex, pixmap);
        }
    }

    void setSubRows(int row, const QVector<TrackSubRow> &subRows)
    {
        if (row < 0 || row >= m_rows.size()) return;
        m_rows[row].subRows = subRows;
        emit dataChanged(index(row, 0), index(row, columnCount() - 1), {TrackTableRoles::SubRowsRole});
    }

    void updateRating(const QString &mediaKey, const QString &recordingSubject,
                      int rating0To100, bool hasUserRating, const QString &ownerKey = {})
    {
        for (int row = 0; row < m_rows.size(); ++row) {
            CatalogueTrackRow &item = m_rows[row];
            const bool subjectMatch = !recordingSubject.isEmpty() && !item.recordingSubject.isEmpty()
                && item.recordingSubject == recordingSubject;
            if (!recordingSubject.isEmpty() && !item.recordingSubject.isEmpty() && !subjectMatch) {
                continue;
            }
            const bool ownerMismatch = !ownerKey.isEmpty() && !item.ownerKey.isEmpty()
                && item.ownerKey != ownerKey;
            const bool keyMatch = !mediaKey.isEmpty() && item.mediaKey == mediaKey && !ownerMismatch
                && (recordingSubject.isEmpty() || !ownerKey.isEmpty());
            if (!keyMatch && !subjectMatch) continue;
            item.rating0To100 = rating0To100;
            item.hasUserRating = hasUserRating;
            if (!recordingSubject.isEmpty() && item.recordingSubject.isEmpty()) {
                item.recordingSubject = recordingSubject;
            }
            const QModelIndex idx = index(row, ColRating);
            emit dataChanged(idx, idx, {RatingRole, Qt::EditRole, Qt::ToolTipRole});
        }
    }

    const CatalogueTrackRow *rowAt(int row) const
    {
        return (row >= 0 && row < m_rows.size()) ? &m_rows.at(row) : nullptr;
    }

    int visibleRowForSourceIndex(int sourceIndex) const
    {
        const auto it = m_sourceIndexToRow.constFind(sourceIndex);
        if (it != m_sourceIndexToRow.cend()) return it.value();
        return (sourceIndex >= 0 && sourceIndex < m_rows.size() && m_rows.at(sourceIndex).sourceIndex < 0)
            ? sourceIndex
            : -1;
    }

    int findRowByMediaKey(const QString &mediaKey) const
    {
        if (mediaKey.isEmpty()) return -1;
        for (int i = 0; i < m_rows.size(); ++i) {
            if (m_rows.at(i).mediaKey == mediaKey) return i;
        }
        return -1;
    }

private:
    void rebuildSourceLookup()
    {
        m_sourceIndexToRow.clear();
        m_sourceIndexToRow.reserve(m_rows.size());
        for (int i = 0; i < m_rows.size(); ++i) {
            if (m_rows.at(i).sourceIndex >= 0) {
                m_sourceIndexToRow.insert(m_rows.at(i).sourceIndex, i);
            }
        }
    }

    void applySortLocked()
    {
        const bool asc = m_sortOrder == Qt::AscendingOrder;
        const int col = m_sortColumn;
        const auto textCmp = [asc](const QString &a, const QString &b) -> int {
            const bool aEmpty = a.trimmed().isEmpty();
            const bool bEmpty = b.trimmed().isEmpty();
            if (aEmpty != bEmpty) return aEmpty ? 1 : -1; // Empty values always sort last.
            const int cmp = QString::localeAwareCompare(a.toCaseFolded(), b.toCaseFolded());
            return asc ? cmp : -cmp;
        };
        std::stable_sort(m_rows.begin(), m_rows.end(), [&](const CatalogueTrackRow &a, const CatalogueTrackRow &b) {
            int cmp = 0;
            switch (col) {
            case ColPosition:
                cmp = a.displayPosition < b.displayPosition ? -1 : (a.displayPosition > b.displayPosition ? 1 : 0);
                cmp = asc ? cmp : -cmp;
                break;
            case ColTitle:
                cmp = textCmp(a.title, b.title);
                break;
            case ColArtist:
                cmp = textCmp(a.artist, b.artist);
                break;
            case ColAlbum:
                cmp = textCmp(a.album, b.album);
                break;
            case ColDate:
                cmp = textCmp(a.date, b.date);
                break;
            case ColRating: {
                const bool aSet = a.rating0To100 >= 0;
                const bool bSet = b.rating0To100 >= 0;
                if (aSet != bSet) return aSet; // Unrated always sorts last.
                if (a.rating0To100 != b.rating0To100) {
                    cmp = a.rating0To100 < b.rating0To100 ? -1 : 1;
                    cmp = asc ? cmp : -cmp;
                }
                break;
            }
            case ColDuration: {
                const bool aKnown = a.durationMs > 0;
                const bool bKnown = b.durationMs > 0;
                if (aKnown != bKnown) return aKnown; // Unknown duration sorts last.
                if (a.durationMs != b.durationMs) {
                    cmp = a.durationMs < b.durationMs ? -1 : 1;
                    cmp = asc ? cmp : -cmp;
                }
                break;
            }
            default:
                break;
            }
            if (cmp != 0) return cmp < 0;
            return a.displayPosition < b.displayPosition;
        });
    }

    QVector<CatalogueTrackRow> m_rows;
    QVector<int> m_hoverRatings;
    QHash<int, int> m_sourceIndexToRow;
    int m_sortColumn = ColPosition;
    Qt::SortOrder m_sortOrder = Qt::AscendingOrder;
};

} // namespace

CatalogueTrackTable::CatalogueTrackTable(QWidget *parent)
    : NavigableTableView(parent)
{
    setModel(new CatalogueTrackModel(this));
    m_delegate = new DenseTableDelegate(this);
    m_delegate->setSubRowColumn(ColTitle);
    setItemDelegate(m_delegate);
    m_ratingDelegate = new StarRatingDelegate(this);
    setItemDelegateForColumn(ColRating, m_ratingDelegate);

    setSortingEnabled(true);
    setSelectionBehavior(QAbstractItemView::SelectRows);
    setSelectionMode(QAbstractItemView::ExtendedSelection);
    setEditTriggers(QAbstractItemView::NoEditTriggers);
    setAlternatingRowColors(true);
    setShowGrid(false);
    setWordWrap(false);
    setFrameShape(QFrame::NoFrame);
    setMouseTracking(true);
    viewport()->setMouseTracking(true);

    horizontalHeader()->setStretchLastSection(false);
    horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    horizontalHeader()->setSectionsMovable(true);
    horizontalHeader()->setHighlightSections(false);
    horizontalHeader()->setSortIndicatorShown(true);
    horizontalHeader()->setSortIndicator(ColPosition, Qt::AscendingOrder);
    horizontalHeader()->setFixedHeight(24);
    horizontalHeader()->setMinimumSectionSize(16);
    horizontalHeader()->setContextMenuPolicy(Qt::CustomContextMenu);
    applyHeaderViewStyle(horizontalHeader(), kTableHeaderStyle);
    applyDefaultColumnOrder(horizontalHeader());

    verticalHeader()->setVisible(false);
    verticalHeader()->setMinimumSectionSize(kMinRowHeight);
    verticalHeader()->setDefaultSectionSize(kDefaultRowHeight);
    setContextMenuPolicy(Qt::CustomContextMenu);

    m_columnLayout = new ResponsiveColumnLayout(this, catalogueResponsiveSpecs(), this);
    m_columnLayout->resetToDefaults();
    m_columnLayout->setUserVisibleColumns(defaultVisibleKeys(m_showPosition, m_showAlbum));

    connect(this, &NavigableTableView::contentsScrolled, this, [this]() {
        updateHoverFromCursor();
        checkNearBottom();
    });
    if (auto *vbar = verticalScrollBar()) {
        connect(vbar, &QScrollBar::valueChanged, this, &CatalogueTrackTable::checkNearBottom);
        connect(vbar, &QScrollBar::rangeChanged, this, [this](int, int) {
            if (m_columnLayout) m_columnLayout->relayout();
        });
    }

    connect(horizontalHeader(), &QHeaderView::sortIndicatorChanged, this,
            [this](int logicalIndex, Qt::SortOrder order) {
                if (logicalIndex == ColCover) {
                    const QSignalBlocker blocker(horizontalHeader());
                    horizontalHeader()->setSortIndicator(m_lastSortColumn, m_lastSortOrder);
                    return;
                }
                m_lastSortColumn = logicalIndex;
                m_lastSortOrder = order;
                updatePlayingRow();
            });
    connect(horizontalHeader(), &QHeaderView::customContextMenuRequested, this, &CatalogueTrackTable::showHeaderMenu);
    connect(this, &QTableView::customContextMenuRequested, this, &CatalogueTrackTable::showCellMenu);
    connect(horizontalHeader(), &QHeaderView::sectionMoved, this, [this]() {
        if (!m_applyingSettings) emit viewSettingsChanged();
    });

    auto *resizer = NeighborColumnResizer::install(
        horizontalHeader(), [](int column) { return minWidthForColumn(column); });
    connect(resizer, qOverload<int, int>(&NeighborColumnResizer::columnResized), this,
            [this](int leftLogical, int rightLogical) {
                m_columnLayout->updateBaselineWidthsForResize(leftLogical, rightLogical);
            });
    connect(m_columnLayout, &ResponsiveColumnLayout::layoutSettingsChanged, this, [this]() {
        if (!m_applyingSettings) emit viewSettingsChanged();
    });

    connect(m_ratingDelegate, &StarRatingDelegate::ratingEdited, this,
            [this](const QModelIndex &index, int rating) {
                if (const CatalogueTrackRow *row = rowAt(index.row())) {
                    emit trackRatingChanged(row->sourceIndex, rating);
                }
            });

    connect(this, &QTableView::doubleClicked, this, [this](const QModelIndex &idx) {
        if (idx.isValid()) emit rowActivated(idx.row());
    });
    connect(selectionModel(), &QItemSelectionModel::selectionChanged, this, [this]() {
        emit selectionRowsChanged(static_cast<int>(selectedRows().size()));
    });

    setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    OverlayScrollBar::install(this, Qt::Vertical);
    OverlayScrollBar::install(this, Qt::Horizontal);
    setSmoothScrollingEnabled(true);
}

void CatalogueTrackTable::setSmoothScrollingEnabled(bool enabled)
{
    if (enabled) {
        if (!m_smoothScroller) {
            m_smoothScroller = SmoothScroller::install(this, Qt::Vertical);
        }
    } else if (m_smoothScroller) {
        delete m_smoothScroller;
        m_smoothScroller = nullptr;
    }
}

void CatalogueTrackTable::setRows(const QVector<CatalogueTrackRow> &rows)
{
    static_cast<CatalogueTrackModel *>(model())->setRows(rows);
    m_hoveredRow = -1;
    m_delegate->setHoveredRow(-1);
    m_ratingDelegate->setHoveredRow(-1);
    m_hoverRatingIndex = QModelIndex();
    updatePlayingRow();
    scheduleRelayout();
}

void CatalogueTrackTable::appendRows(const QVector<CatalogueTrackRow> &rows)
{
    static_cast<CatalogueTrackModel *>(model())->appendRows(rows);
    updatePlayingRow();
    scheduleRelayout();
}

void CatalogueTrackTable::clearRows()
{
    static_cast<CatalogueTrackModel *>(model())->clearRows();
    m_hoveredRow = -1;
    m_delegate->setHoveredRow(-1);
    m_delegate->setPlayingRow(-1);
    m_ratingDelegate->setHoveredRow(-1);
    m_ratingDelegate->setPlayingRow(-1);
    m_hoverRatingIndex = QModelIndex();
}

void CatalogueTrackTable::setRowCover(int row, const QPixmap &pixmap)
{
    static_cast<CatalogueTrackModel *>(model())->setCover(row, pixmap);
}

void CatalogueTrackTable::setRowCoverBySourceIndex(int sourceIndex, const QPixmap &pixmap)
{
    static_cast<CatalogueTrackModel *>(model())->setCoverBySourceIndex(sourceIndex, pixmap);
}

void CatalogueTrackTable::setRowSubRows(int row, const QVector<TrackSubRow> &subRows)
{
    static_cast<CatalogueTrackModel *>(model())->setSubRows(row, subRows);
    if (subRows.isEmpty()) {
        verticalHeader()->resizeSection(row, verticalHeader()->defaultSectionSize());
    } else {
        verticalHeader()->resizeSection(row, verticalHeader()->defaultSectionSize()
                                                 + static_cast<int>(subRows.size()) * 20 + 4);
    }
}

void CatalogueTrackTable::updateTrackRating(const QString &mediaKey, const QString &recordingSubject,
                                            int rating0To100, bool hasUserRating, const QString &ownerKey)
{
    static_cast<CatalogueTrackModel *>(model())->updateRating(mediaKey, recordingSubject,
                                                              rating0To100, hasUserRating, ownerKey);
}

void CatalogueTrackTable::setPlayingMediaKey(const QString &mediaKey)
{
    if (m_playingMediaKey == mediaKey) return;
    m_playingMediaKey = mediaKey;
    updatePlayingRow();
}

void CatalogueTrackTable::setShowPositionColumn(bool show)
{
    m_showPosition = show;
    QSet<QString> vis = m_columnLayout->userVisibleColumns();
    if (show) vis.insert(QStringLiteral("position"));
    else vis.remove(QStringLiteral("position"));
    m_applyingSettings = true;
    m_columnLayout->setUserVisibleColumns(vis);
    m_applyingSettings = false;
}

void CatalogueTrackTable::setShowAlbumColumn(bool show)
{
    m_showAlbum = show;
    QSet<QString> vis = m_columnLayout->userVisibleColumns();
    if (show) vis.insert(QStringLiteral("album"));
    else vis.remove(QStringLiteral("album"));
    m_applyingSettings = true;
    m_columnLayout->setUserVisibleColumns(vis);
    m_applyingSettings = false;
}

void CatalogueTrackTable::setArtworkFitMode(ArtworkFitMode mode, bool emitChanged)
{
    if (m_delegate->artworkFitMode() == mode) return;
    m_delegate->setArtworkFitMode(mode);
    viewport()->update();
    if (emitChanged && !m_applyingSettings) emit viewSettingsChanged();
}

ArtworkFitMode CatalogueTrackTable::artworkFitMode() const
{
    return m_delegate->artworkFitMode();
}

int CatalogueTrackTable::sortColumn() const
{
    return m_lastSortColumn;
}

Qt::SortOrder CatalogueTrackTable::sortOrder() const
{
    return m_lastSortOrder;
}

int CatalogueTrackTable::rowCount() const
{
    return model()->rowCount();
}

int CatalogueTrackTable::visibleRowForSourceIndex(int sourceIndex) const
{
    return static_cast<const CatalogueTrackModel *>(model())->visibleRowForSourceIndex(sourceIndex);
}

QVector<int> CatalogueTrackTable::selectedRows() const
{
    QVector<int> rows;
    if (!selectionModel()) return rows;
    const auto indices = selectionModel()->selectedRows();
    rows.reserve(indices.size());
    for (const QModelIndex &idx : indices) rows.append(idx.row());
    std::sort(rows.begin(), rows.end());
    return rows;
}

const CatalogueTrackRow *CatalogueTrackTable::rowAt(int row) const
{
    return static_cast<const CatalogueTrackModel *>(model())->rowAt(row);
}

int CatalogueTrackTable::rowHeightValue() const
{
    return verticalHeader()->defaultSectionSize();
}

void CatalogueTrackTable::setRowHeightValue(int height, bool emitChanged)
{
    const int clamped = std::clamp(height, kMinRowHeight, kMaxRowHeight);
    if (verticalHeader()->defaultSectionSize() == clamped) return;
    verticalHeader()->setDefaultSectionSize(clamped);
    viewport()->update();
    if (emitChanged && !m_applyingSettings) emit viewSettingsChanged();
}

QString CatalogueTrackTable::viewSettingsJson() const
{
    QJsonObject root;
    root.insert(QStringLiteral("schemaVersion"), kSettingsSchemaVersion);
    root.insert(QStringLiteral("rowHeight"), verticalHeader()->defaultSectionSize());
    root.insert(QStringLiteral("artworkFitMode"), artworkFitModeToString(artworkFitMode()));
    root.insert(QStringLiteral("headerState"), QString::fromLatin1(horizontalHeader()->saveState().toBase64()));
    QJsonArray order;
    for (int v = 0; v < static_cast<int>(std::size(kColumns)); ++v) {
        if (const ColumnSpec *spec = specForColumn(horizontalHeader()->logicalIndex(v))) {
            order.append(QString::fromLatin1(spec->key));
        }
    }
    root.insert(QStringLiteral("order"), order);
    QJsonArray visible;
    for (const QString &key : m_columnLayout->userVisibleColumns()) visible.append(key);
    root.insert(QStringLiteral("visible"), visible);
    m_columnLayout->writeSavedWidthsJson(&root);
    m_columnLayout->writePrioritiesJson(&root);
    m_columnLayout->writeMinimumWidthsJson(&root);
    m_columnLayout->writeDropOrderJson(&root);
    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact));
}

void CatalogueTrackTable::applyViewSettingsJson(const QString &json)
{
    if (json.trimmed().isEmpty()) return;
    const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8());
    if (!doc.isObject()) return;
    const QJsonObject root = doc.object();
    const int schemaVersion = root.value(QStringLiteral("schemaVersion")).toInt(1);

    m_applyingSettings = true;
    const QSignalBlocker headerBlocker(horizontalHeader());

    if (root.contains(QStringLiteral("rowHeight"))) {
        setRowHeightValue(root.value(QStringLiteral("rowHeight")).toInt(kDefaultRowHeight), false);
    }
    if (root.contains(QStringLiteral("artworkFitMode"))) {
        setArtworkFitMode(artworkFitModeFromString(root.value(QStringLiteral("artworkFitMode")).toString()), false);
    }
    if (schemaVersion >= kSettingsSchemaVersion) {
        const QByteArray headerState = QByteArray::fromBase64(root.value(QStringLiteral("headerState")).toString().toLatin1());
        if (!headerState.isEmpty()) {
            horizontalHeader()->restoreState(headerState);
            horizontalHeader()->setSortIndicator(m_lastSortColumn, m_lastSortOrder);
        }
    }
    if (root.value(QStringLiteral("order")).isArray()) {
        int targetVisual = 0;
        for (const QJsonValue &val : root.value(QStringLiteral("order")).toArray()) {
            const QString key = val.toString();
            for (const ColumnSpec &spec : kColumns) {
                if (key == QLatin1String(spec.key)) {
                    const int cur = horizontalHeader()->visualIndex(spec.index);
                    if (cur >= 0 && cur != targetVisual) horizontalHeader()->moveSection(cur, targetVisual);
                    ++targetVisual;
                    break;
                }
            }
        }
        if (schemaVersion < kSettingsSchemaVersion) {
            applyDefaultColumnOrder(horizontalHeader());
        }
    }
    horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    m_columnLayout->applyPrioritiesJson(root);
    m_columnLayout->applyMinimumWidthsJson(root);
    m_columnLayout->applyDropOrderJson(root);
    m_columnLayout->applySavedWidthsJson(root);
    if (root.value(QStringLiteral("visible")).isArray()) {
        QSet<QString> vis;
        for (const QJsonValue &val : root.value(QStringLiteral("visible")).toArray()) {
            vis.insert(val.toString());
        }
        if (schemaVersion < kSettingsSchemaVersion) {
            vis.insert(QStringLiteral("date"));
            vis.insert(QStringLiteral("rating"));
        }
        vis.insert(QStringLiteral("title"));
        m_columnLayout->setUserVisibleColumns(vis);
    }
    m_columnLayout->relayout();
    m_applyingSettings = false;
}

void CatalogueTrackTable::resetViewSettings()
{
    m_applyingSettings = true;
    const QSignalBlocker headerBlocker(horizontalHeader());
    for (const ColumnSpec &spec : kColumns) {
        horizontalHeader()->setSectionResizeMode(spec.index, QHeaderView::Interactive);
    }
    applyDefaultColumnOrder(horizontalHeader());
    m_columnLayout->resetToDefaults();
    m_columnLayout->setUserVisibleColumns(defaultVisibleKeys(m_showPosition, m_showAlbum));
    setRowHeightValue(kDefaultRowHeight, false);
    setArtworkFitMode(ArtworkFitMode::Fit, false);
    m_lastSortColumn = ColPosition;
    m_lastSortOrder = Qt::AscendingOrder;
    horizontalHeader()->setSortIndicator(ColPosition, Qt::AscendingOrder);
    sortByColumn(ColPosition, Qt::AscendingOrder);
    m_applyingSettings = false;
    emit viewSettingsChanged();
}

void CatalogueTrackTable::mouseMoveEvent(QMouseEvent *event)
{
    const QModelIndex idx = indexAt(event->pos());
    setHoveredRow(idx.isValid() ? idx.row() : -1);
    const QModelIndex ratingIdx = idx.isValid() && idx.column() == ColRating ? idx : QModelIndex();
    if (m_hoverRatingIndex.isValid() && m_hoverRatingIndex != ratingIdx) {
        model()->setData(m_hoverRatingIndex, StarRating::unset, HoverRatingRole);
    }
    m_hoverRatingIndex = ratingIdx;
    NavigableTableView::mouseMoveEvent(event);
}

void CatalogueTrackTable::leaveEvent(QEvent *event)
{
    setHoveredRow(-1);
    if (m_hoverRatingIndex.isValid()) {
        model()->setData(m_hoverRatingIndex, StarRating::unset, HoverRatingRole);
        m_hoverRatingIndex = QModelIndex();
    }
    NavigableTableView::leaveEvent(event);
}

void CatalogueTrackTable::wheelEvent(QWheelEvent *event)
{
    if (ui::applyCtrlWheelRowHeight(event, verticalHeader()->defaultSectionSize(),
                                    kMinRowHeight, kMaxRowHeight,
                                    [this](int h) { setRowHeightValue(h, true); })) {
        return;
    }
    NavigableTableView::wheelEvent(event);
}

void CatalogueTrackTable::showHeaderMenu(const QPoint &pos)
{
    QMenu menu(this);
    const QSet<QString> visible = m_columnLayout->userVisibleColumns();
    for (const ColumnSpec &spec : kColumns) {
        const QString key = QString::fromLatin1(spec.key);
        QAction *act = menu.addAction(QString::fromLatin1(spec.label));
        act->setCheckable(true);
        act->setChecked(visible.contains(key));
        if (spec.index == ColTitle) act->setEnabled(false); // Title always visible.
        connect(act, &QAction::toggled, this, [this, key](bool checked) {
            QSet<QString> next = m_columnLayout->userVisibleColumns();
            if (checked) next.insert(key);
            else next.remove(key);
            next.insert(QStringLiteral("title"));
            m_columnLayout->setUserVisibleColumns(next);
            emit viewSettingsChanged();
        });
    }
    menu.addSeparator();
    appendArtworkFitModeMenu(menu, artworkFitMode(), [this](ArtworkFitMode mode) {
        setArtworkFitMode(mode, true);
    });
    QMenu *priorityMenu = menu.addMenu(QStringLiteral("Responsive priority"));
    for (const ColumnSpec &spec : kColumns) {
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
    menu.addAction(QStringLiteral("Responsive column options..."), this, [this]() {
        ResponsiveColumnOptionsDialog dlg(m_columnLayout, responsiveColumnOptions(), this);
        if (dlg.exec() == QDialog::Accepted) {
            emit viewSettingsChanged();
        }
    });
    menu.addAction(QStringLiteral("Reset columns and row height"), this, &CatalogueTrackTable::resetViewSettings);
    menu.exec(horizontalHeader()->viewport()->mapToGlobal(pos));
}

void CatalogueTrackTable::showCellMenu(const QPoint &pos)
{
    const QModelIndex idx = indexAt(pos);
    if (!idx.isValid()) return;
    if (selectionModel() && !selectionModel()->isRowSelected(idx.row(), QModelIndex())) {
        selectRow(idx.row());
    }
    const QVector<int> rows = selectedRows();
    if (!rows.isEmpty()) {
        emit rowsContextMenuRequested(rows, viewport()->mapToGlobal(pos));
    }
}

void CatalogueTrackTable::setHoveredRow(int row)
{
    if (m_hoveredRow == row) return;
    const int previous = m_hoveredRow;
    m_hoveredRow = row;
    m_delegate->setHoveredRow(row);
    m_ratingDelegate->setHoveredRow(row);
    if (previous >= 0 && previous < model()->rowCount()) {
        model()->setData(model()->index(previous, ColRating), StarRating::unset, HoverRatingRole);
    }
    viewport()->update();
}

void CatalogueTrackTable::updateHoverFromCursor()
{
    const QPoint pos = viewport()->mapFromGlobal(QCursor::pos());
    if (!viewport()->rect().contains(pos)) {
        setHoveredRow(-1);
        return;
    }
    const QModelIndex idx = indexAt(pos);
    setHoveredRow(idx.isValid() ? idx.row() : -1);
}

void CatalogueTrackTable::updatePlayingRow()
{
    const int row = static_cast<const CatalogueTrackModel *>(model())->findRowByMediaKey(m_playingMediaKey);
    m_delegate->setPlayingRow(row);
    m_ratingDelegate->setPlayingRow(row);
    viewport()->update();
}

void CatalogueTrackTable::checkNearBottom()
{
    auto *vbar = verticalScrollBar();
    if (!vbar || vbar->maximum() <= 0 || vbar->value() <= 0) return;
    if (verticalScrollMode() == QAbstractItemView::ScrollPerItem) {
        const int threshold = std::max(1, vbar->maximum() - 8);
        if (vbar->value() >= threshold) {
            emit nearBottomReached();
        }
    } else {
        const int threshold = std::max(1, vbar->maximum() - 180);
        if (vbar->value() >= threshold) {
            emit nearBottomReached();
        }
    }
}

void CatalogueTrackTable::scheduleRelayout()
{
    if (m_relayoutScheduled) return;
    m_relayoutScheduled = true;
    QTimer::singleShot(0, this, [this]() {
        m_relayoutScheduled = false;
        if (m_columnLayout) m_columnLayout->relayout();
    });
}

void CatalogueTrackTable::refreshTheme()
{
    NavigableTableView::refreshTheme();
    applyHeaderViewStyle(horizontalHeader(), kTableHeaderStyle, true);
    viewport()->update();
    horizontalHeader()->viewport()->update();
}

void CatalogueTrackTable::changeEvent(QEvent *event)
{
    NavigableTableView::changeEvent(event);
    if (event->type() == QEvent::PaletteChange
        || event->type() == QEvent::ApplicationPaletteChange
        || event->type() == QEvent::StyleChange
        || event->type() == QEvent::ThemeChange) {
        const bool force = event->type() == QEvent::ApplicationPaletteChange
            || event->type() == QEvent::ThemeChange;
        applyHeaderViewStyle(horizontalHeader(), kTableHeaderStyle, force);
        viewport()->update();
        horizontalHeader()->viewport()->update();
    }
}
