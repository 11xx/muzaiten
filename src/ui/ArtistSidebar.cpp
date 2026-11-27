#include "ui/ArtistSidebar.h"

#include "core/Artist.h"
#include "ui/OverlayScrollBar.h"
#include "ui/PanelBorderStyle.h"
#include "ui/ReadFailureBanner.h"
#include "ui/RowHeightWheel.h"
#include "ui/SelectionColors.h"

#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QEvent>
#include <QFrame>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QListView>
#include <QMenu>
#include <QPainter>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QStandardItemModel>
#include <QStyledItemDelegate>
#include <QStyle>
#include <QTabBar>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <algorithm>
#include <array>

namespace {

class ArtistSidebarDelegate final : public QStyledItemDelegate {
public:
    explicit ArtistSidebarDelegate(QObject *parent = nullptr)
        : QStyledItemDelegate(parent)
    {
    }

    QSize sizeHint(const QStyleOptionViewItem &, const QModelIndex &index) const override
    {
        return index.data(Qt::SizeHintRole).toSize().isValid() ? index.data(Qt::SizeHintRole).toSize() : QSize(120, 20);
    }

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        QStyleOptionViewItem opt(option);
        initStyleOption(&opt, index);
        opt.text.clear();
        const bool selected = opt.state & QStyle::State_Selected;
        const bool hovered = opt.state & QStyle::State_MouseOver;
        if (selected) {
            painter->fillRect(opt.rect, SelectionColors::selectedFill(opt));
        } else if (hovered) {
            QColor hover = opt.palette.color(QPalette::Highlight);
            hover.setAlpha(34);
            painter->fillRect(opt.rect, hover);
        } else if (index.row() % 2 == 1) {
            painter->fillRect(opt.rect, opt.palette.color(QPalette::AlternateBase));
        }

        const QRect textRect = option.rect.adjusted(6, 0, -6, 0);
        const QString name = index.data(Qt::DisplayRole).toString();
        const QVariant countValue = index.data(Qt::UserRole + 1);
        const bool showCount = index.data(Qt::UserRole + 2).toBool();

        painter->save();
        painter->setPen(selected ? SelectionColors::selectedText(option) : option.palette.color(QPalette::Text));
        QRect nameRect = textRect;
        if (showCount && countValue.isValid()) {
            const QString count = QString::number(countValue.toInt());
            const int countWidth = option.fontMetrics.horizontalAdvance(count) + 8;
            nameRect.setRight(textRect.right() - countWidth);
            painter->setPen(selected ? SelectionColors::selectedText(option) : option.palette.color(QPalette::Disabled, QPalette::Text));
            painter->drawText(textRect, Qt::AlignRight | Qt::AlignVCenter, count);
            painter->setPen(selected ? SelectionColors::selectedText(option) : option.palette.color(QPalette::Text));
        }
        painter->drawText(nameRect, Qt::AlignLeft | Qt::AlignVCenter, option.fontMetrics.elidedText(name, Qt::ElideRight, nameRect.width()));
        painter->restore();
    }
};

QString tabBarStyleSheet(const QWidget *widget)
{
    return QStringLiteral(
        "QTabBar::tab {"
        "  border: 1px solid %1;"
        "  border-bottom: 0;"
        "  border-top-left-radius: 3px;"
        "  border-top-right-radius: 3px;"
        "  padding: 2px 9px;"
        "  margin: 0 1px 0 0;"
        "  min-height: 16px;"
        "  background: palette(button);"
        "}"
        "QTabBar::tab:selected {"
        "  background: palette(base);"
        "  color: palette(text);"
        "}"
        "QTabBar::tab:!selected {"
        "  color: palette(window-text);"
        "}"
        "QTabBar::tab:disabled {"
        "  color: palette(disabled, window-text);"
        "}").arg(panelSeparatorColorCss(widget));
}

QString artistListStyleSheet(const QWidget *widget)
{
    return panelBorderStyleSheet(
        QStringLiteral("QListView#ArtistList"),
        panelAllBorders(),
        widget);
}

QString groupButtonStyleSheet(const QWidget *widget)
{
    return QStringLiteral(
        "QToolButton#ArtistSidebarGroupButton {"
        "  border: 1px solid %1;"
        "  border-radius: 3px;"
        "  padding: 1px 18px 1px 6px;"
        "  background: palette(button);"
        "  color: palette(button-text);"
        "  text-align: left;"
        "}"
        "QToolButton#ArtistSidebarGroupButton:hover {"
        "  background: palette(base);"
        "}"
        "QToolButton#ArtistSidebarGroupButton::menu-indicator {"
        "  subcontrol-origin: padding;"
        "  subcontrol-position: right center;"
        "  right: 5px;"
        "}").arg(panelSeparatorColorCss(widget));
}

constexpr std::array<BrowseGroupMode, 6> kGroupModes{
    BrowseGroupMode::AlbumArtist,
    BrowseGroupMode::AlbumArtistCombined,
    BrowseGroupMode::TrackArtist,
    BrowseGroupMode::Genre,
    BrowseGroupMode::Year,
    BrowseGroupMode::Composer,
};

} // namespace

ArtistSidebar::ArtistSidebar(QWidget *parent)
    : QWidget(parent)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(6, 0, 6, 6);
    layout->setSpacing(5);

    m_tabBar = new QTabBar(this);
    m_tabBar->addTab(QStringLiteral("Library"));
    m_tabBar->addTab(QStringLiteral("MPD"));
    m_tabBar->setExpanding(false);
    m_tabBar->setDocumentMode(true);
    m_tabBar->setDrawBase(false);
    m_tabBar->setFixedHeight(22);
    m_tabBar->setTabEnabled(1, false);
    m_tabBar->setVisible(false);
    layout->addWidget(m_tabBar);

    connect(m_tabBar, &QTabBar::currentChanged, this, &ArtistSidebar::librarySourceChanged);

    m_groupButton = new QToolButton(this);
    m_groupButton->setObjectName(QStringLiteral("ArtistSidebarGroupButton"));
    m_groupButton->setFixedHeight(22);
    m_groupButton->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    m_groupButton->setPopupMode(QToolButton::InstantPopup);
    m_groupButton->setToolButtonStyle(Qt::ToolButtonTextOnly);
    m_groupButton->setToolTip(QStringLiteral("Group library sidebar entries"));
    m_groupMenu = new QMenu(m_groupButton);
    m_groupActions = new QActionGroup(m_groupMenu);
    m_groupActions->setExclusive(true);
    for (const BrowseGroupMode mode : kGroupModes) {
        QAction *action = m_groupMenu->addAction(browseGroupModeLabel(mode));
        action->setCheckable(true);
        action->setData(browseGroupModeKey(mode));
        m_groupActions->addAction(action);
        connect(action, &QAction::triggered, this, [this, mode]() {
            setGroupMode(mode);
        });
    }
    m_groupButton->setMenu(m_groupMenu);
    m_groupButton->setVisible(false);
    updateGroupButton();
    layout->addWidget(m_groupButton);

    m_failureBanner = new ReadFailureBanner(this);
    m_failureBanner->setObjectName(QStringLiteral("ArtistReadFailureBanner"));
    connect(m_failureBanner, &ReadFailureBanner::retryRequested, this, &ArtistSidebar::retryRequested);
    layout->addWidget(m_failureBanner);

    m_model = new QStandardItemModel(this);
    m_emptyMessage = new QLabel(QStringLiteral("Loading artists…"), this);
    m_emptyMessage->setObjectName(QStringLiteral("ArtistListStatus"));
    m_emptyMessage->setTextFormat(Qt::PlainText);
    m_emptyMessage->setWordWrap(true);
    layout->addWidget(m_emptyMessage);

    m_view = new QListView(this);
    m_view->setObjectName(QStringLiteral("ArtistList"));
    m_view->setModel(m_model);
    m_view->setItemDelegate(new ArtistSidebarDelegate(this));
    m_view->setFrameShape(QFrame::NoFrame);
    m_view->setUniformItemSizes(true);
    m_view->setVerticalScrollMode(QAbstractItemView::ScrollPerItem);
    m_view->setContextMenuPolicy(Qt::CustomContextMenu);
    m_view->viewport()->installEventFilter(this);
    OverlayScrollBar::install(m_view);
    layout->addWidget(m_view, 1);

    connect(m_view, &QListView::clicked, this, [this](const QModelIndex &index) {
        emit artistSelected(index.data(Qt::UserRole).toString());
    });
    connect(m_view, &QListView::customContextMenuRequested, this, &ArtistSidebar::showContextMenu);
    restyleChrome();
}

void ArtistSidebar::setEmptyMessage(const QString &message)
{
    m_emptyMessage->setVisible(m_model->rowCount() == 0 && !m_failureBanner->hasError());
    if (m_model->rowCount() == 0) m_emptyMessage->setText(message);
}

void ArtistSidebar::setLoadError(const Async::Error &error, bool refreshFailed)
{
    m_failureBanner->showError(error, refreshFailed);
    if (m_model->rowCount() == 0) {
        m_emptyMessage->setVisible(false);
    }
}

void ArtistSidebar::clearLoadError()
{
    m_failureBanner->clearError();
    if (m_model->rowCount() == 0) {
        m_emptyMessage->setVisible(true);
    }
}

bool ArtistSidebar::hasLoadError() const
{
    return m_failureBanner != nullptr && m_failureBanner->hasError();
}

void ArtistSidebar::setArtists(const QVector<Artist> &artists)
{
    clearLoadError();
    // Preserve the user's selection + scroll across the clear/repopulate, so a
    // background refresh (the metadata fill re-runs this often) doesn't reset the
    // list to the top or yank it back to the selected artist.
    const QModelIndex previousIndex = m_view->currentIndex();
    const QString previousArtist = previousIndex.isValid() ? previousIndex.data(Qt::UserRole).toString() : QString();
    const int previousScroll = m_view->verticalScrollBar()->value();

    m_model->clear();
    for (const Artist &artist : artists) {
        auto *item = new QStandardItem(artist.name);
        item->setEditable(false);
        item->setData(artist.selectionKey(), Qt::UserRole);
        item->setToolTip(artist.browseDetail);
        item->setData(artist.albumCount, Qt::UserRole + 1);
        item->setData(m_showAlbumCount, Qt::UserRole + 2);
        m_model->appendRow(item);
    }
    setEmptyMessage((!m_groupingAvailable || isArtistBrowseGroupMode(m_groupMode))
        ? QStringLiteral("No artists in this library.")
        : QStringLiteral("No entries in this library."));
    applyRowHeight();

    if (!previousArtist.isEmpty() && selectArtist(previousArtist, /*reveal=*/false)) {
        m_view->verticalScrollBar()->setValue(previousScroll);
    } else if (m_model->rowCount() > 0 && !m_view->currentIndex().isValid()) {
        setCurrentRow(0);
    }
}

void ArtistSidebar::setMpdAvailable(bool available)
{
    m_mpdAvailable = available;
    m_tabBar->setVisible(available);
    m_tabBar->setTabEnabled(1, available);
    if (!available && m_tabBar->currentIndex() == 1) {
        m_tabBar->setCurrentIndex(0);
    }
}

void ArtistSidebar::setLibrarySourceIndex(int index)
{
    const int safeIndex = (index == 1 && m_mpdAvailable) ? 1 : 0;
    const QSignalBlocker blocker(m_tabBar);
    m_tabBar->setCurrentIndex(safeIndex);
}

void ArtistSidebar::setGroupingAvailable(bool available)
{
    m_groupingAvailable = available;
    if (m_groupButton != nullptr) {
        m_groupButton->setVisible(available);
    }
}

void ArtistSidebar::setGroupMode(BrowseGroupMode mode, bool emitSignals)
{
    const bool changed = m_groupMode != mode;
    m_groupMode = mode;
    updateGroupButton();
    if (changed && emitSignals) {
        emit viewSettingsChanged();
        emit groupModeChanged(m_groupMode);
    }
}

void ArtistSidebar::updateGroupButton()
{
    if (m_groupButton != nullptr) {
        m_groupButton->setText(QStringLiteral("Group: %1").arg(browseGroupModeLabel(m_groupMode)));
    }
    if (m_groupActions != nullptr) {
        const QString targetKey = browseGroupModeKey(m_groupMode);
        for (QAction *action : m_groupActions->actions()) {
            const QSignalBlocker blocker(action);
            action->setChecked(action->data().toString() == targetKey);
        }
    }
}

bool ArtistSidebar::selectArtist(const QString &artistName, bool reveal)
{
    if (artistName.isEmpty()) {
        return false;
    }

    for (int row = 0; row < m_model->rowCount(); ++row) {
        const QModelIndex index = m_model->index(row, 0);
        if (index.data(Qt::UserRole).toString() != artistName) {
            continue;
        }

        const QSignalBlocker blocker(m_view->selectionModel());
        m_view->selectionModel()->select(index, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
        m_view->setCurrentIndex(index);
        if (reveal) {
            m_view->scrollTo(index, QAbstractItemView::EnsureVisible);
        }
        return true;
    }
    return false;
}

QWidget *ArtistSidebar::navigationWidget() const
{
    return m_view;
}

void ArtistSidebar::setNavigationScrollPadding(int rows)
{
    m_navigationScrollPadding = std::max(0, rows);
}

int ArtistSidebar::rowCount() const
{
    return m_model != nullptr ? m_model->rowCount() : 0;
}

int ArtistSidebar::currentRow() const
{
    const QModelIndex index = m_view != nullptr ? m_view->currentIndex() : QModelIndex();
    return index.isValid() ? index.row() : -1;
}

QString ArtistSidebar::currentArtistName() const
{
    const QModelIndex index = m_view != nullptr ? m_view->currentIndex() : QModelIndex();
    return index.isValid() ? index.data(Qt::DisplayRole).toString() : QString();
}

QString ArtistSidebar::currentArtistKey() const
{
    const QModelIndex index = m_view->currentIndex();
    return index.data(Qt::UserRole).toString();
}

QString ArtistSidebar::artistNameForKey(const QString &key) const
{
    if (m_model == nullptr || key.isEmpty()) {
        return QString();
    }
    for (int row = 0; row < m_model->rowCount(); ++row) {
        const QModelIndex index = m_model->index(row, 0);
        if (index.data(Qt::UserRole).toString() == key) {
            return index.data(Qt::DisplayRole).toString();
        }
    }
    return QString();
}

void ArtistSidebar::setCurrentRow(int row)
{
    setCurrentRow(row, 0);
}

void ArtistSidebar::setCurrentRow(int row, int scrollDirection)
{
    if (m_model == nullptr || m_view == nullptr || m_model->rowCount() == 0) {
        return;
    }
    const int safeRow = std::clamp(row, 0, m_model->rowCount() - 1);
    const QModelIndex index = m_model->index(safeRow, 0);
    const int previousTopRow = m_view->verticalScrollBar() != nullptr ? m_view->verticalScrollBar()->value() : 0;
    m_view->selectionModel()->select(index, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    m_view->setCurrentIndex(index);
    scrollRowToNavigationAnchor(safeRow, scrollDirection, previousTopRow);
}

void ArtistSidebar::moveCurrentRow(int delta, bool activate)
{
    if (rowCount() == 0) {
        return;
    }
    const int row = currentRow() >= 0 ? currentRow() : 0;
    setCurrentRow(std::clamp(row + delta, 0, rowCount() - 1), delta);
    if (activate) {
        activateCurrentArtist();
    }
}

void ArtistSidebar::scrollRowToNavigationAnchor(int row, int direction, int previousTopRow)
{
    if (m_model == nullptr || m_view == nullptr || m_view->verticalScrollBar() == nullptr || m_view->viewport() == nullptr) {
        return;
    }

    const int rowHeightPx = std::max(1, m_rowHeight);
    const int visibleRows = std::max(1, m_view->viewport()->height() / rowHeightPx);
    const int padding = std::clamp(m_navigationScrollPadding, 0, std::max(0, visibleRows - 1));
    QScrollBar *bar = m_view->verticalScrollBar();
    const int topRow = std::clamp(previousTopRow, bar->minimum(), bar->maximum());
    int desiredTop = topRow;

    if (direction > 0) {
        const int anchor = visibleRows - 1 - padding;
        if (row - topRow > anchor) {
            desiredTop = row - anchor;
        }
    } else if (direction < 0) {
        const int anchor = padding;
        if (row - topRow < anchor) {
            desiredTop = row - anchor;
        }
    } else {
        if (row < topRow) {
            desiredTop = row;
        } else if (row >= topRow + visibleRows) {
            desiredTop = row - visibleRows + 1;
        }
    }

    desiredTop = std::clamp(desiredTop, bar->minimum(), bar->maximum());
    if (desiredTop != bar->value()) {
        bar->setValue(desiredTop);
    }
}

void ArtistSidebar::activateCurrentArtist()
{
    const QModelIndex index = m_view != nullptr ? m_view->currentIndex() : QModelIndex();
    if (index.isValid()) {
        emit artistSelected(index.data(Qt::UserRole).toString());
    }
}

QVector<Search::MatchDocument> ArtistSidebar::searchDocuments() const
{
    QVector<Search::MatchDocument> docs;
    if (m_model == nullptr) {
        return docs;
    }
    docs.reserve(m_model->rowCount());
    for (int row = 0; row < m_model->rowCount(); ++row) {
        const QModelIndex index = m_model->index(row, 0);
        const QString name = index.data(Qt::DisplayRole).toString();
        docs.push_back({
            row,
            {
                Search::makeField(Search::MatchFieldRole::Title, name, 400),
                Search::makeField(Search::MatchFieldRole::Artist, name, 300),
                Search::makeField(Search::MatchFieldRole::Free, name, 100),
            },
            {},
        });
    }
    return docs;
}

QString ArtistSidebar::viewSettingsJson() const
{
    QJsonObject root;
    root.insert(QStringLiteral("showAlbumCount"), m_showAlbumCount);
    root.insert(QStringLiteral("rowHeight"), m_rowHeight);
    root.insert(QStringLiteral("groupBy"), browseGroupModeKey(m_groupMode));
    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact));
}

void ArtistSidebar::applyViewSettingsJson(const QString &json)
{
    if (json.isEmpty()) {
        return;
    }

    const QJsonObject root = QJsonDocument::fromJson(json.toUtf8()).object();
    m_showAlbumCount = root.value(QStringLiteral("showAlbumCount")).toBool(true);
    m_rowHeight = std::clamp(root.value(QStringLiteral("rowHeight")).toInt(18), 18, 40);
    setGroupMode(browseGroupModeFromKey(root.value(QStringLiteral("groupBy")).toString()), false);
    applyRowHeight();
}

void ArtistSidebar::resetViewSettings()
{
    const bool groupChanged = m_groupMode != BrowseGroupMode::AlbumArtist;
    m_showAlbumCount = true;
    m_rowHeight = 18;
    m_groupMode = BrowseGroupMode::AlbumArtist;
    updateGroupButton();
    applyRowHeight();
    emit viewSettingsChanged();
    if (groupChanged) {
        emit groupModeChanged(m_groupMode);
    }
}

void ArtistSidebar::applyRowHeight()
{
    for (int row = 0; row < m_model->rowCount(); ++row) {
        m_model->item(row)->setData(m_showAlbumCount, Qt::UserRole + 2);
        m_model->item(row)->setData(QSize(120, m_rowHeight), Qt::SizeHintRole);
    }
    if (m_view != nullptr) {
        m_view->viewport()->update();
    }
}

bool ArtistSidebar::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_view->viewport() && event->type() == QEvent::Wheel) {
        auto *wheel = static_cast<QWheelEvent *>(event);
        if (ui::applyCtrlWheelRowHeight(wheel, m_rowHeight, 18, 40, [this](int h) {
                m_rowHeight = h;
                applyRowHeight();
                emit viewSettingsChanged();
            })) {
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void ArtistSidebar::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (event->type() == QEvent::PaletteChange
        || event->type() == QEvent::ApplicationPaletteChange
        || event->type() == QEvent::StyleChange) {
        restyleChrome();
        if (m_view != nullptr) {
            m_view->viewport()->update();
        }
    }
}

void ArtistSidebar::restyleChrome()
{
    if (m_tabBar != nullptr) {
        const QString style = tabBarStyleSheet(m_tabBar);
        if (m_tabBar->styleSheet() != style) {
            m_tabBar->setStyleSheet(style);
        }
    }
    if (m_groupButton != nullptr) {
        const QString style = groupButtonStyleSheet(m_groupButton);
        if (m_groupButton->styleSheet() != style) {
            m_groupButton->setStyleSheet(style);
        }
    }
    if (m_view != nullptr) {
        const QString style = artistListStyleSheet(m_view);
        if (m_view->styleSheet() != style) {
            m_view->setStyleSheet(style);
        }
    }
}

void ArtistSidebar::showContextMenu(const QPoint &pos)
{
    QMenu menu(this);
    const QModelIndex index = m_view->indexAt(pos);
    const bool artistMode = !m_groupingAvailable || isArtistBrowseGroupMode(m_groupMode);
    if (index.isValid()) {
        const QString artistName = index.data(Qt::UserRole).toString();
        if (!artistName.isEmpty()) {
            QAction *playArtist = menu.addAction(artistMode
                ? QStringLiteral("Play all by artist")
                : QStringLiteral("Play all in group"));
            connect(playArtist, &QAction::triggered, this, [this, artistName]() {
                emit artistPlayRequested(artistName);
            });
            QAction *addArtist = menu.addAction(QStringLiteral("Add all to queue"));
            connect(addArtist, &QAction::triggered, this, [this, artistName]() {
                emit artistAddToQueueRequested(artistName);
            });
            if (artistMode) {
                QAction *startArtistRadio = menu.addAction(QStringLiteral("Start Artist Radio"));
                connect(startArtistRadio, &QAction::triggered, this, [this, artistName]() {
                    emit startArtistRadioRequested(artistName);
                });
            }
            menu.addSeparator();
        }
    }
    if (m_groupingAvailable) {
        QMenu *groupSubmenu = menu.addMenu(QStringLiteral("Group by"));
        auto *actions = new QActionGroup(groupSubmenu);
        actions->setExclusive(true);
        for (const BrowseGroupMode mode : kGroupModes) {
            QAction *action = groupSubmenu->addAction(browseGroupModeLabel(mode));
            action->setCheckable(true);
            action->setChecked(mode == m_groupMode);
            actions->addAction(action);
            connect(action, &QAction::triggered, this, [this, mode]() {
                setGroupMode(mode);
            });
        }
        menu.addSeparator();
    }
    QAction *showCount = menu.addAction(QStringLiteral("Show album count"));
    showCount->setCheckable(true);
    showCount->setChecked(m_showAlbumCount);
    connect(showCount, &QAction::toggled, this, [this](bool checked) {
        m_showAlbumCount = checked;
        applyRowHeight();
        emit viewSettingsChanged();
    });
    menu.addSeparator();
    QAction *reset = menu.addAction(QStringLiteral("Reset sidebar layout to defaults"));
    connect(reset, &QAction::triggered, this, &ArtistSidebar::resetViewSettings);
    menu.exec(m_view->viewport()->mapToGlobal(pos));
}
