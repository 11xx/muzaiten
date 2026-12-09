#include "ui/MusicExplorerView.h"
#include "ui/ReadFailureBanner.h"
#include <QPointer>

#include "core/HumanQuantity.h"
#include "core/TrackDisplay.h"
#include "scanner/ArtworkCache.h"
#include "ui/ArtworkImageQt.h"
#include "scanner/ArtworkSizing.h"
#include "ui/AlbumArtFallback.h"
#include "ui/OverlayScrollBar.h"
#include "ui/PanelBorderStyle.h"
#include "ui/SelectionColors.h"
#include "ui/SmoothScroller.h"
#include "ui/StarRating.h"

#include <QApplication>
#include <QContextMenuEvent>
#include <QDynamicPropertyChangeEvent>
#include <QFocusEvent>
#include <QGridLayout>
#include <QHeaderView>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QResizeEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QSet>
#include <QStyleOptionViewItem>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>

namespace {
constexpr int kCardWidth = 204;
constexpr int kCardHeight = 292;
constexpr int kArtSize = 176;
constexpr int kPanelPointerHeight = 12;
constexpr int kPanelRadius = 7;
constexpr int kPanelMarginX = 4;
constexpr int kPanelTopPadding = 18;
constexpr int kPanelBottomPadding = 10;
constexpr int kAlbumBatchTokenBase = 10000;

int yearFromAlbum(const Album &album)
{
    for (const QString &candidate : {album.originalDate, album.date}) {
        bool ok = false;
        const int year = candidate.trimmed().left(4).toInt(&ok);
        if (ok) {
            return year;
        }
    }
    return 0;
}

QString displayYearFromAlbum(const Album &album)
{
    return trackdisplay::displayDate(album.originalDate, album.date);
}

Qt::Alignment alignmentFromString(const QString &value)
{
    if (value == QStringLiteral("left")) {
        return Qt::AlignLeft;
    }
    if (value == QStringLiteral("right")) {
        return Qt::AlignRight;
    }
    return Qt::AlignHCenter;
}

QString alignmentToString(Qt::Alignment alignment)
{
    if (alignment & Qt::AlignLeft) {
        return QStringLiteral("left");
    }
    if (alignment & Qt::AlignRight) {
        return QStringLiteral("right");
    }
    return QStringLiteral("center");
}

QColor averageColor(const QImage &image)
{
    if (image.isNull()) {
        return {};
    }
    const QImage small = image.scaled(8, 8, Qt::IgnoreAspectRatio, Qt::SmoothTransformation).convertToFormat(QImage::Format_RGB32);
    qint64 r = 0;
    qint64 g = 0;
    qint64 b = 0;
    int count = 0;
    for (int y = 0; y < small.height(); ++y) {
        for (int x = 0; x < small.width(); ++x) {
            const QColor c = QColor::fromRgb(small.pixel(x, y));
            r += c.red();
            g += c.green();
            b += c.blue();
            ++count;
        }
    }
    return count > 0 ? QColor(int(r / count), int(g / count), int(b / count)) : QColor();
}

QColor blend(const QColor &a, const QColor &b, qreal amountB)
{
    const qreal amountA = 1.0 - amountB;
    return QColor(qRound(a.red() * amountA + b.red() * amountB),
                  qRound(a.green() * amountA + b.green() * amountB),
                  qRound(a.blue() * amountA + b.blue() * amountB));
}

QColor expandedPanelPrimaryColor(const QPalette &palette, const QColor &tint)
{
    const QColor base = palette.color(QPalette::Base);
    const bool dark = palette.color(QPalette::Window).lightness() < 128;
    QColor color = tint.isValid() ? blend(base, tint, dark ? 0.09 : 0.055) : base;
    color.setAlpha(255);
    return color;
}

QColor expandedPanelAlternateColor(const QPalette &palette, const QColor &tint)
{
    const QColor base = palette.color(QPalette::Base);
    const QColor alternate = palette.color(QPalette::AlternateBase);
    const bool dark = palette.color(QPalette::Window).lightness() < 128;
    if (!tint.isValid()) {
        return alternate == base ? blend(base, palette.color(QPalette::Window), dark ? 0.18 : 0.07) : alternate;
    }
    return blend(base, tint, dark ? 0.16 : 0.10);
}

void addRoundedPanelPath(QPainterPath *path, const QRect &panelRect, int pointerX)
{
    const int radius = std::min(kPanelRadius, std::min(panelRect.width(), panelRect.height()) / 2);
    const int px = std::clamp(pointerX, panelRect.left() + radius + 13, panelRect.right() - radius - 13);
    const int leftBase = px - 13;
    const int rightBase = px + 13;

    path->moveTo(panelRect.left() + radius, panelRect.top());
    path->lineTo(leftBase, panelRect.top());
    path->lineTo(px, 1);
    path->lineTo(rightBase, panelRect.top());
    path->lineTo(panelRect.right() - radius, panelRect.top());
    path->quadTo(panelRect.right(), panelRect.top(), panelRect.right(), panelRect.top() + radius);
    path->lineTo(panelRect.right(), panelRect.bottom() - radius);
    path->quadTo(panelRect.right(), panelRect.bottom(), panelRect.right() - radius, panelRect.bottom());
    path->lineTo(panelRect.left() + radius, panelRect.bottom());
    path->quadTo(panelRect.left(), panelRect.bottom(), panelRect.left(), panelRect.bottom() - radius);
    path->lineTo(panelRect.left(), panelRect.top() + radius);
    path->quadTo(panelRect.left(), panelRect.top(), panelRect.left() + radius, panelRect.top());
    path->closeSubpath();
}
}

class MusicExplorerView::AlbumCard final : public QWidget {
public:
    AlbumCard(MusicExplorerView *owner, int row, QWidget *parent)
        : QWidget(parent)
        , m_owner(owner)
        , m_row(row)
    {
        setFocusPolicy(Qt::NoFocus);
        setMouseTracking(true);
        // Paint every pixel ourselves (background included) so a repaint is a
        // single atomic frame. Without this the non-opaque card is composited
        // over the parent, and a repaint during a layout reflow (expand/collapse)
        // can briefly show the art blank before it is redrawn.
        setAttribute(Qt::WA_OpaquePaintEvent, true);
    }

    void setAlbum(const Album &album)
    {
        m_album = album;
        const auto count = QStringLiteral("%1 tracks").arg(album.trackCount);
        QStringList details{count};
        if (album.effectiveRating0To100 >= 0)
            details << StarRating::exactText(album.effectiveRating0To100);
        if (!album.browseDetail.isEmpty()) details << album.browseDetail;
        setToolTip(details.join(u'\n'));
        update();
    }

    void setArtwork(const QImage &image)
    {
        m_art = image;
        update();
    }

    QImage artwork() const { return m_art; }

    void setCurrent(bool current)
    {
        if (m_current == current) return;
        m_current = current;
        update();
    }

    void setExpanded(bool expanded)
    {
        if (m_expanded == expanded) return;
        m_expanded = expanded;
        update();
    }

    void setMetrics(int cellWidth, int cellHeight, int artSize, int starSize, Qt::Alignment textAlignment)
    {
        m_artSize = artSize;
        m_starSize = starSize;
        m_textAlignment = textAlignment;
        setFixedSize(cellWidth, cellHeight);
        update();
    }

protected:
    void mousePressEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton) {
            m_owner->setCurrentRow(m_row);
            QPointer<MusicExplorerView> owner(m_owner);
            QTimer::singleShot(0, m_owner, [owner]() {
                if (owner != nullptr) {
                    owner->expandCurrentAlbum(false);
                }
            });
            event->accept();
            return;
        }
        QWidget::mousePressEvent(event);
    }

    void mouseDoubleClickEvent(QMouseEvent *event) override
    {
        // No double-click-to-play: mirror the library album grid, where a
        // double click must not replace the queue. Playing an album goes through
        // the right-click menu (or selecting tracks in the expanded tracklist).
        // Absorb the left double click so it neither plays nor re-expands.
        if (event->button() == Qt::LeftButton) {
            event->accept();
            return;
        }
        QWidget::mouseDoubleClickEvent(event);
    }

    void contextMenuEvent(QContextMenuEvent *event) override
    {
        m_owner->setCurrentRow(m_row);
        m_owner->showAlbumContextMenu(m_row, event->globalPos());
    }

    void paintEvent(QPaintEvent *) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, true);

        QStyleOptionViewItem option;
        option.initFrom(this);
        option.widget = this;
        // Read selection colors from the Active group regardless of the window's
        // activation state: whether the panel reads as focused is decided by
        // isActiveMainPanel (mainPanelActive / real focus), not by the OS window
        // being active, so window (de)activation must not repaint a new color.
        option.palette.setCurrentColorGroup(QPalette::Active);
        // Opaque background fill (WA_OpaquePaintEvent): matches the grid's Window
        // color so the card blends into the surrounding spacing.
        painter.fillRect(rect(), option.palette.color(QPalette::Window));
        const QRect outer = rect().adjusted(2, 2, -3, -3);
        // The current (selected) card gets a filled highlight; when it is also
        // the expanded one it keeps the softer translucent connector tint that
        // blends into the panel below.
        const bool filledSelection = m_current && !m_expanded;
        if (m_expanded) {
            QColor fill = option.palette.color(QPalette::Highlight);
            fill.setAlpha(56);
            painter.setPen(Qt::NoPen);
            painter.setBrush(fill);
            painter.drawRoundedRect(outer, 7, 7);
        } else if (m_current) {
            // Match the library album grid: the full active highlight when this
            // panel holds focus, dimmed only when another panel is active.
            painter.setPen(Qt::NoPen);
            painter.setBrush(SelectionColors::selectedFill(option));
            painter.drawRoundedRect(outer, 7, 7);
        } else if (underMouse()) {
            QColor hover = option.palette.color(QPalette::Highlight);
            hover.setAlpha(24);
            painter.setPen(Qt::NoPen);
            painter.setBrush(hover);
            painter.drawRoundedRect(outer, 7, 7);
        }

        const int left = (width() - m_artSize) / 2;
        const QRect artRect(left, 10, m_artSize, m_artSize);
        if (!m_art.isNull()) {
            painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
            painter.drawImage(artRect, m_art);
        } else {
            QIcon(AlbumArtFallback::resourcePath(palette())).paint(&painter, artRect);
        }

        const QRect titleRect(left, artRect.bottom() + 8, m_artSize, fontMetrics().height() * 2 + 2);
        painter.setPen(filledSelection ? SelectionColors::selectedText(option)
                                        : palette().color(QPalette::Text));
        painter.drawText(titleRect, m_textAlignment | Qt::AlignTop | Qt::TextWordWrap,
                         fontMetrics().elidedText(m_album.title, Qt::ElideRight, m_artSize * 2));

        const QString year = displayYearFromAlbum(m_album);
        if (!year.isEmpty()) {
            painter.setPen(filledSelection ? SelectionColors::selectedText(option)
                                           : palette().color(QPalette::Disabled, QPalette::Text));
            painter.drawText(QRect(left, titleRect.bottom() + 2, m_artSize, fontMetrics().height()),
                             m_textAlignment | Qt::AlignVCenter, year);
        }

        StarRating::paint(&painter,
                          QRect(left + (m_artSize - (m_starSize * 5)) / 2, height() - (m_starSize + 10), m_starSize * 5, m_starSize),
                          m_album.effectiveRating0To100,
                          StarRating::unset,
                          palette(),
                          m_starSize);
    }

private:
    MusicExplorerView *m_owner = nullptr;
    Album m_album;
    QImage m_art;
    int m_row = -1;
    int m_artSize = kArtSize;
    int m_starSize = 18;
    Qt::Alignment m_textAlignment = Qt::AlignHCenter;
    bool m_current = false;
    bool m_expanded = false;
};

class MusicExplorerView::ExpandedPanel final : public QWidget {
public:
    explicit ExpandedPanel(QWidget *parent = nullptr)
        : QWidget(parent)
    {
        setAutoFillBackground(false);
        // Paint every pixel (the Window margins around the rounded body included)
        // so a repaint is atomic and does not flash during expand/collapse.
        setAttribute(Qt::WA_OpaquePaintEvent, true);
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(12, kPanelTopPadding, 12, kPanelBottomPadding);
        layout->setSpacing(0);
    }

    void setPointerX(int x)
    {
        if (m_pointerX == x) return;
        m_pointerX = x;
        update();
    }

    int pointerX() const { return m_pointerX; }

    void setTint(const QColor &tint)
    {
        m_tint = tint;
        update();
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, true);

        const QColor base = palette().color(QPalette::Base);
        const QColor window = palette().color(QPalette::Window);
        painter.fillRect(rect(), window);
        const QColor tint = m_tint;
        const bool dark = window.lightness() < 128;
        const QColor body = expandedPanelPrimaryColor(palette(), tint);
        QColor body2 = blend(base, tint, dark ? 0.055 : 0.035);
        if (!tint.isValid()) {
            body2 = blend(base, window, dark ? 0.10 : 0.04);
        }
        body2.setAlpha(255);

        const QRect panelRect = rect().adjusted(kPanelMarginX, kPanelPointerHeight, -kPanelMarginX, -1);
        QPainterPath path;
        addRoundedPanelPath(&path, panelRect, m_pointerX);

        QLinearGradient gradient(panelRect.topLeft(), panelRect.bottomRight());
        gradient.setColorAt(0.0, body);
        gradient.setColorAt(0.72, body2);
        gradient.setColorAt(1.0, blend(body2, window, dark ? 0.10 : 0.05));
        painter.fillPath(path, gradient);

        if (tint.isValid()) {
            QRadialGradient leftGlow(QPointF(panelRect.left() + panelRect.width() * 0.22,
                                             panelRect.top() + panelRect.height() * 0.18),
                                     panelRect.width() * 0.68);
            QColor glow = tint;
            glow.setAlpha(dark ? 42 : 30);
            QColor clear = tint;
            clear.setAlpha(0);
            leftGlow.setColorAt(0.0, glow);
            leftGlow.setColorAt(1.0, clear);
            painter.fillPath(path, leftGlow);

            QRadialGradient rightGlow(QPointF(panelRect.right() - panelRect.width() * 0.18,
                                              panelRect.bottom() - panelRect.height() * 0.10),
                                      panelRect.width() * 0.55);
            QColor right = blend(tint, window, dark ? 0.45 : 0.62);
            right.setAlpha(dark ? 24 : 20);
            rightGlow.setColorAt(0.0, right);
            rightGlow.setColorAt(1.0, clear);
            painter.fillPath(path, rightGlow);
        }

        QColor edge = tint.isValid()
            ? blend(palette().color(QPalette::Mid), tint, dark ? 0.18 : 0.12)
            : palette().color(QPalette::Mid);
        edge.setAlpha(dark ? 150 : 120);
        painter.setPen(QPen(edge, 1));
        painter.drawPath(path);
    }

private:
    int m_pointerX = 40;
    QColor m_tint;
};

MusicExplorerView::MusicExplorerView(QWidget *parent)
    : QWidget(parent)
{
    setFocusPolicy(Qt::StrongFocus);
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);

    m_albumFailureBanner = new ReadFailureBanner(this);
    m_albumFailureBanner->setObjectName(QStringLiteral("MusicExplorerAlbumFailureBanner"));
    connect(m_albumFailureBanner, &ReadFailureBanner::retryRequested,
            this, &MusicExplorerView::albumRetryRequested);
    outer->addWidget(m_albumFailureBanner);

    m_scroll = new QScrollArea(this);
    m_scroll->setWidgetResizable(true);
    m_scroll->setFrameShape(QFrame::NoFrame);
    m_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    OverlayScrollBar::install(m_scroll, Qt::Vertical);
    SmoothScroller::install(m_scroll, Qt::Vertical);
    m_scroll->viewport()->installEventFilter(this);
    m_scroll->viewport()->setContextMenuPolicy(Qt::CustomContextMenu);
    m_content = new QWidget(m_scroll);
    m_content->setContextMenuPolicy(Qt::CustomContextMenu);
    m_rows = new QVBoxLayout(m_content);
    m_rows->setContentsMargins(8, 8, 8, 8);
    m_rows->setSpacing(8);
    m_scroll->setWidget(m_content);
    outer->addWidget(m_scroll, 1);

    m_trackFailureBanner = new ReadFailureBanner(this);
    m_trackFailureBanner->setObjectName(QStringLiteral("MusicExplorerTrackFailureBanner"));
    connect(m_trackFailureBanner, &ReadFailureBanner::retryRequested,
            this, &MusicExplorerView::refreshExpandedTracks);

    m_inlineTrackTable = new TrackTable(this);
    m_inlineTrackTable->setChrome(TrackTableChrome::Inline);
    m_inlineTrackTable->setAutoHeightToRows(true);
    m_inlineTrackTable->installEventFilter(this);
    m_inlineTrackTable->viewport()->installEventFilter(this);

    connect(m_inlineTrackTable, &TrackTable::trackActivated, this, &MusicExplorerView::trackActivated);
    connect(m_inlineTrackTable, &TrackTable::playNextRequested, this, &MusicExplorerView::trackPlayNextRequested);
    connect(m_inlineTrackTable, &TrackTable::addToQueueRequested, this, &MusicExplorerView::trackAddToQueueRequested);
    connect(m_inlineTrackTable, &TrackTable::playNextTemporaryRequested, this, &MusicExplorerView::trackPlayNextTemporaryRequested);
    connect(m_inlineTrackTable, &TrackTable::addToQueueTemporaryRequested, this, &MusicExplorerView::trackAddToQueueTemporaryRequested);
    connect(m_inlineTrackTable, &TrackTable::addToPlaylistRequested, this, &MusicExplorerView::trackAddToPlaylistRequested);
    connect(m_inlineTrackTable, &TrackTable::findFileRequested, this, &MusicExplorerView::findFileRequested);
    connect(m_inlineTrackTable, &TrackTable::propertiesRequested, this, &MusicExplorerView::propertiesRequested);
    connect(m_inlineTrackTable, &TrackTable::startRadioRequested, this, &MusicExplorerView::startRadioRequested);
    connect(m_inlineTrackTable, &TrackTable::startArtistRadioRequested, this, &MusicExplorerView::startArtistRadioRequested);
    connect(m_inlineTrackTable, &TrackTable::trackFlagChanged, this, &MusicExplorerView::trackFlagChanged);
    connect(m_inlineTrackTable, &TrackTable::trackRatingChanged, this, &MusicExplorerView::trackRatingChanged);
    connect(m_inlineTrackTable, &TrackTable::viewSettingsChanged, this, &MusicExplorerView::trackTableViewSettingsChanged);
    connect(m_scroll->viewport(), &QWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
        showBackgroundContextMenu(m_scroll->viewport()->mapToGlobal(pos));
    });
    connect(m_content, &QWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
        showBackgroundContextMenu(m_content->mapToGlobal(pos));
    });
}

MusicExplorerView::~MusicExplorerView()
{
    if (qApp != nullptr) {
        qApp->removeEventFilter(this);
    }
}

void MusicExplorerView::setArtworkCache(ArtworkCache *cache)
{
    if (m_artworkCache == cache) return;
    if (m_artworkCache != nullptr) {
        disconnect(m_artworkCache, nullptr, this, nullptr);
    }
    m_artworkCache = cache;
    if (m_inlineTrackTable != nullptr) {
        m_inlineTrackTable->setArtworkCache(cache);
    }
    if (m_artworkCache != nullptr) {
        connect(m_artworkCache, &ArtworkCache::artworkReady, this, [this](const QString &token, const ArtworkImage &image, quint64 generation) {
            if (generation != quint64(m_artworkGeneration) || !token.startsWith(QStringLiteral("musicExplorer:"))) return;
            bool ok = false;
            const int row = token.mid(QStringLiteral("musicExplorer:").size()).toInt(&ok) - kAlbumBatchTokenBase;
            if (!ok || row < 0 || row >= m_albums.size()) return;
            const QImage qimage = artworkImageToQImage(image);
            const QString title = m_albums.at(row).selectionKey();
            recordArtworkImage(title, qimage);
            if (row < m_cards.size() && m_cards.at(row) != nullptr) {
                m_cards.at(row)->setArtwork(qimage);
            }
            if (row == m_expandedAlbumRow && m_expandedPanel != nullptr) {
                refreshExpandedPanelBackdrop();
            }
        });
        connect(m_artworkCache, &ArtworkCache::artworkMissing, this, [this](const QString &token, quint64 generation) {
            if (generation != quint64(m_artworkGeneration) || !token.startsWith(QStringLiteral("musicExplorer:"))) return;
            bool ok = false;
            const int row = token.mid(QStringLiteral("musicExplorer:").size()).toInt(&ok) - kAlbumBatchTokenBase;
            if (!ok || row < 0 || row >= m_albums.size()) return;
            if (row == m_expandedAlbumRow && m_expandedPanel != nullptr) {
                refreshExpandedPanelBackdrop();
            }
        });
    }
    requestVisibleArtwork();
}

void MusicExplorerView::setAlbumLoadError(const Async::Error &error, bool refreshFailed)
{
    if (m_albumFailureBanner != nullptr) {
        m_albumFailureBanner->showError(error, refreshFailed);
    }
}

void MusicExplorerView::clearAlbumLoadError()
{
    if (m_albumFailureBanner != nullptr) {
        m_albumFailureBanner->clearError();
    }
}

bool MusicExplorerView::hasAlbumLoadError() const
{
    return m_albumFailureBanner != nullptr && m_albumFailureBanner->hasError();
}

bool MusicExplorerView::hasTrackLoadError() const
{
    return m_trackFailureBanner != nullptr && m_trackFailureBanner->hasError();
}

void MusicExplorerView::setAlbums(const QVector<Album> &albums)
{
    clearAlbumLoadError();
    const QString currentTitle = m_currentAlbumRow >= 0 && m_currentAlbumRow < m_albums.size()
        ? m_albums.at(m_currentAlbumRow).selectionKey()
        : QString();
    QVector<Album> sorted = albums;
    const auto direction = m_sortDescending
        ? MusicSort::SortDirection::Descending
        : MusicSort::SortDirection::Ascending;
    std::stable_sort(sorted.begin(), sorted.end(),
                     MusicSort::makeComparator<Album>(m_sortField, direction, m_sortReverseGroups));
    // Redundant refreshes (re-selecting the same artist, a rating change
    // elsewhere, returning to the view) pass the same album set in the same
    // sorted order. Rebuilding for those would clear artwork and recreate every
    // card, flashing the grid, so skip only when both source and sorted order match.
    if (albums == m_sourceAlbums && sorted == m_albums) {
        return;
    }

    const bool sameOrderAndDirs = m_cards.size() == sorted.size()
        && m_albums.size() == sorted.size()
        && !m_gridRows.isEmpty()
        && std::ranges::equal(m_albums, sorted, [](const Album &a, const Album &b) {
               return a.selectionKey() == b.selectionKey()
                   && a.representativeDir == b.representativeDir;
           });
    if (sameOrderAndDirs) {
        m_sourceAlbums = albums;
        bool refreshExpanded = false;
        for (int row = 0; row < sorted.size(); ++row) {
            const Album &previous = m_albums.at(row);
            const Album &updated = sorted.at(row);
            if (previous == updated) {
                continue;
            }
            if (row == m_expandedAlbumRow) {
                refreshExpanded = true;
            }
            m_albums[row] = updated;
            if (m_cards.at(row) != nullptr) {
                m_cards.at(row)->setAlbum(updated);
            }
        }
        if (refreshExpanded) {
            refreshExpandedTracks();
        }
        return;
    }

    QHash<QString, QString> previousDirs;
    previousDirs.reserve(m_albums.size());
    for (const Album &album : m_albums) {
        previousDirs.insert(album.selectionKey(), album.representativeDir);
    }
    m_sourceAlbums = albums;
    m_albums = std::move(sorted);
    // Keep cached art only for albums that survive with an unchanged
    // representative directory so cards don't blank on re-sort, while dropping
    // stale covers when an album moves directories or goes away. The generation
    // bump invalidates in-flight requests indexed against the old rows/dirs.
    QSet<QString> retainedTitles;
    retainedTitles.reserve(m_albums.size());
    for (const Album &album : m_albums) {
        const QString key = album.selectionKey();
        const auto prior = previousDirs.constFind(key);
        if (prior != previousDirs.cend() && prior.value() == album.representativeDir) {
            retainedTitles.insert(key);
        }
    }
    for (auto it = m_artByTitle.begin(); it != m_artByTitle.end();) {
        if (retainedTitles.contains(it.key())) {
            ++it;
        } else {
            m_artByTitleBytes = std::max<qint64>(0, m_artByTitleBytes - static_cast<qint64>(it.value().sizeInBytes()));
            if (const auto pos = m_artLruPos.find(it.key()); pos != m_artLruPos.end()) {
                m_artLru.erase(pos.value());
                m_artLruPos.erase(pos);
            }
            it = m_artByTitle.erase(it);
        }
    }
    ++m_artworkGeneration;
    const int current = rowForKey(currentTitle);
    if (current >= 0) {
        m_currentAlbumRow = current;
    } else if (m_currentAlbumRow >= m_albums.size()) {
        m_currentAlbumRow = m_albums.isEmpty() ? -1 : 0;
    } else if (m_currentAlbumRow < 0 && !m_albums.isEmpty()) {
        m_currentAlbumRow = 0;
    }
    const int expanded = rowForKey(m_expandedAlbumKey);
    m_expandedAlbumRow = expanded;
    if (expanded < 0) m_expandedAlbumKey.clear();
    rebuildLayout();
}

void MusicExplorerView::setTrackProvider(std::function<void(const Album &, QObject *, std::function<void(QVector<Track>)>)> provider)
{
    if (!provider) {
        setTrackResultProvider({});
        return;
    }
    setTrackResultProvider([provider = std::move(provider)](const Album &album, QObject *context,
        std::function<void(Async::Result<QVector<Track>>)> done) {
        provider(album, context, [done = std::move(done)](QVector<Track> tracks) {
            Async::Result<QVector<Track>> result;
            result.status = Async::Status::Ok;
            result.value = std::move(tracks);
            done(std::move(result));
        });
    });
}

void MusicExplorerView::setTrackResultProvider(
    std::function<void(const Album &, QObject *, std::function<void(Async::Result<QVector<Track>>)>)> provider)
{
    m_trackProvider = std::move(provider);
    refreshExpandedTracks();
}

void MusicExplorerView::setTrackFlagResolver(std::function<std::optional<bool>(const Track &, const QString &)> resolver)
{
    m_inlineTrackTable->setTrackFlagResolver(std::move(resolver));
}

void MusicExplorerView::setQueueIsPlaylistSourced(bool sourced)
{
    m_queueIsPlaylistSourced = sourced;
    m_inlineTrackTable->setQueueIsPlaylistSourced(sourced);
}

void MusicExplorerView::applyAlbumGridViewSettingsJson(const QString &json)
{
    if (!json.isEmpty()) {
        const QJsonObject root = QJsonDocument::fromJson(json.toUtf8()).object();
        m_cellWidth = std::clamp(root.value(QStringLiteral("cellWidth")).toInt(kCardWidth), 160, 320);
        m_cellHeight = std::clamp(root.value(QStringLiteral("cellHeight")).toInt(kCardHeight), 240, 400);
        m_artSize = std::clamp(root.value(QStringLiteral("artSize")).toInt(kArtSize), 96, 260);
        m_spacing = std::clamp(root.value(QStringLiteral("spacing")).toInt(6), 0, 24);
        m_starSize = std::clamp(root.value(QStringLiteral("starSize")).toInt(18), 18, 28);
        m_textAlignment = alignmentFromString(root.value(QStringLiteral("textAlignment")).toString(QStringLiteral("center")));
        m_sortField = MusicSort::sortFieldFromString(root.value(QStringLiteral("sortField")).toString(), MusicSort::SortField::Year);
        m_sortDescending = root.value(QStringLiteral("sortDescending")).toBool(true);
        m_sortReverseGroups = root.value(QStringLiteral("sortReverseGroups")).toBool(false);
    }
    applySortedAlbums(m_sourceAlbums);
    rebuildLayout();
}

QString MusicExplorerView::albumGridViewSettingsJson() const
{
    QJsonObject root;
    root.insert(QStringLiteral("cellWidth"), m_cellWidth);
    root.insert(QStringLiteral("cellHeight"), m_cellHeight);
    root.insert(QStringLiteral("artSize"), m_artSize);
    root.insert(QStringLiteral("spacing"), m_spacing);
    root.insert(QStringLiteral("textAlignment"), alignmentToString(m_textAlignment));
    root.insert(QStringLiteral("starSize"), m_starSize);
    root.insert(QStringLiteral("sortField"), MusicSort::sortFieldToString(m_sortField));
    root.insert(QStringLiteral("sortDescending"), m_sortDescending);
    root.insert(QStringLiteral("sortReverseGroups"), m_sortReverseGroups);
    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact));
}

void MusicExplorerView::applyTrackTableViewSettingsJson(const QString &json)
{
    m_inlineTrackTable->applyViewSettingsJson(json);
}

QString MusicExplorerView::trackTableViewSettingsJson() const
{
    return m_inlineTrackTable->viewSettingsJson();
}

void MusicExplorerView::setNavigationScrollPadding(int rows)
{
    m_inlineTrackTable->setNavigationScrollPadding(rows);
}

int MusicExplorerView::rowCount() const
{
    return static_cast<int>(m_albums.size());
}

void MusicExplorerView::setCurrentRow(int row)
{
    setCurrentRowInternal(row, true);
}

void MusicExplorerView::moveCurrentByGrid(int horizontal, int vertical)
{
    if (m_albums.isEmpty()) return;
    const int row = m_currentAlbumRow >= 0 ? m_currentAlbumRow : 0;
    setCurrentRowInternal(std::clamp(row + horizontal + vertical * m_columnCount, 0, static_cast<int>(m_albums.size()) - 1), true);
}

void MusicExplorerView::expandCurrentAlbum(bool focusTracks)
{
    setExpandedAlbumRow(m_currentAlbumRow, focusTracks);
}

void MusicExplorerView::collapseExpandedAlbum()
{
    clearExpandedAlbum();
}

void MusicExplorerView::activateCurrentAlbum()
{
    expandCurrentAlbum(false);
}

QString MusicExplorerView::currentAlbumTitle() const
{
    return m_currentAlbumRow >= 0 && m_currentAlbumRow < m_albums.size() ? m_albums.at(m_currentAlbumRow).title : QString();
}

QString MusicExplorerView::expandedAlbumTitle() const
{
    return m_expandedAlbumRow >= 0 && m_expandedAlbumRow < m_albums.size() ? m_albums.at(m_expandedAlbumRow).title : QString();
}

QString MusicExplorerView::currentAlbumKey() const
{
    return m_currentAlbumRow >= 0 && m_currentAlbumRow < m_albums.size()
        ? m_albums.at(m_currentAlbumRow).selectionKey()
        : QString();
}

QStringList MusicExplorerView::albumTitlesForAction() const
{
    const QString title = currentAlbumKey();
    return title.isEmpty() ? QStringList{} : QStringList{title};
}

void MusicExplorerView::addCurrentAlbumToQueue()
{
    for (const QString &title : albumTitlesForAction()) {
        emit albumAddToQueueRequested(title);
    }
}

void MusicExplorerView::addCurrentAlbumToPlaylist()
{
    emit albumAddToPlaylistRequested(albumTitlesForAction());
}

void MusicExplorerView::playNextCurrentAlbum()
{
    for (const QString &title : albumTitlesForAction()) {
        emit albumPlayNextRequested(title);
    }
}

void MusicExplorerView::selectAlbumTitle(const QString &albumTitle, bool focusTracks)
{
    const int row = rowForKey(albumTitle);
    if (row < 0) return;
    setCurrentRowInternal(row, true);
    setExpandedAlbumRow(row, focusTracks);
}

bool MusicExplorerView::selectTrackByPath(const QString &path)
{
    if (m_expandedAlbumKey.isEmpty()) {
        return false;
    }
    if (!m_inlineTrackTable->selectTrackByPath(path)) {
        return false;
    }
    m_inlineTrackTable->setFocus(Qt::OtherFocusReason);
    return true;
}
bool MusicExplorerView::selectTrackByKey(const QString &key)
{
    if (m_expandedAlbumKey.isEmpty()) {
        return false;
    }
    if (!m_inlineTrackTable->selectTrackByKey(key)) {
        return false;
    }
    m_inlineTrackTable->setFocus(Qt::OtherFocusReason);
    return true;
}

int MusicExplorerView::trackRowCount() const
{
    return m_inlineTrackTable != nullptr ? m_inlineTrackTable->rowCount() : 0;
}

int MusicExplorerView::currentTrackRow() const
{
    return m_inlineTrackTable != nullptr ? m_inlineTrackTable->currentRow() : -1;
}

void MusicExplorerView::setCurrentTrackRow(int row)
{
    setCurrentTrackRow(row, 0);
}

void MusicExplorerView::setCurrentTrackRow(int row, int scrollDirection)
{
    if (m_inlineTrackTable == nullptr) {
        return;
    }
    if (m_expandedAlbumKey.isEmpty()) {
        expandCurrentAlbum(false);
    }
    m_inlineTrackTable->setCurrentRow(row, scrollDirection);
    ensureInlineTrackVisible(scrollDirection);
}

int MusicExplorerView::expandedPanelCountForTests() const
{
    return m_expandedPanel != nullptr ? 1 : 0;
}

int MusicExplorerView::pointerXForTests() const
{
    return m_expandedPanel != nullptr ? m_expandedPanel->pointerX() : -1;
}

QVector<Search::MatchDocument> MusicExplorerView::albumSearchDocuments() const
{
    QVector<Search::MatchDocument> docs;
    docs.reserve(m_albums.size());
    for (int row = 0; row < m_albums.size(); ++row) {
        const Album &album = m_albums.at(row);
        const QString free = QStringLiteral("%1 %2 %3 %4").arg(album.title, album.albumArtistName, album.date, album.originalDate);
        QVector<Search::MatchNumeric> numeric;
        const int year = yearFromAlbum(album);
        if (year > 0) numeric.push_back({Search::TermKind::Year, year});
        if (album.effectiveRating0To100 >= 0) numeric.push_back({Search::TermKind::Rating, album.effectiveRating0To100});
        docs.push_back({row,
                        {
                            Search::makeField(Search::MatchFieldRole::Album, album.title, 400),
                            Search::makeField(Search::MatchFieldRole::AlbumArtist, album.albumArtistName, 300),
                            Search::makeField(Search::MatchFieldRole::Free, free, 100),
                        },
                        numeric});
    }
    return docs;
}

QVector<Search::MatchDocument> MusicExplorerView::trackSearchDocuments() const
{
    return m_inlineTrackTable->searchDocuments();
}

bool MusicExplorerView::eventFilter(QObject *watched, QEvent *event)
{
    if (m_scroll != nullptr && watched == m_scroll->viewport() && event->type() == QEvent::Resize && !m_rebuildingLayout) {
        const int columns = columnCountForWidth(availableGridWidth());
        const bool metricsChanged = recomputeEffectiveMetrics();
        if (columns != m_columnCount || metricsChanged) {
            rebuildLayoutLater();
        } else {
            updateExpandedPanelGeometry();
        }
    }
    if (m_inlineTrackTable != nullptr
        && (watched == m_inlineTrackTable || watched == m_inlineTrackTable->viewport())
        && event->type() == QEvent::KeyPress) {
        if (handleInlineTrackKey(static_cast<QKeyEvent *>(event))) {
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void MusicExplorerView::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    const int columns = columnCountForWidth(availableGridWidth());
    const bool metricsChanged = recomputeEffectiveMetrics();
    if (columns != m_columnCount || metricsChanged) {
        rebuildLayoutLater();
    } else {
        updateExpandedPanelGeometry();
    }
}

bool MusicExplorerView::event(QEvent *event)
{
    switch (event->type()) {
    // The current card's highlight follows this panel's active state (see
    // SelectionColors::isActiveMainPanel), so repaint it whenever focus moves
    // in/out or PanelSearchController toggles the mainPanelActive property. Skip
    // focus events caused by the OS window (de)activating — that is idle
    // behavior that leaves the panel's active state unchanged, so a repaint
    // would only flash the grid.
    case QEvent::FocusIn:
    case QEvent::FocusOut:
        if (static_cast<QFocusEvent *>(event)->reason() != Qt::ActiveWindowFocusReason) {
            refreshActiveHighlight();
        }
        break;
    case QEvent::DynamicPropertyChange:
        if (static_cast<QDynamicPropertyChangeEvent *>(event)->propertyName() == "mainPanelActive") {
            refreshActiveHighlight();
        }
        break;
    case QEvent::DevicePixelRatioChange:
        requestVisibleArtwork();
        break;
    default:
        break;
    }
    return QWidget::event(event);
}

void MusicExplorerView::refreshActiveHighlight()
{
    for (const int row : {m_currentAlbumRow, m_expandedAlbumRow}) {
        if (row >= 0 && row < m_cards.size() && m_cards.at(row) != nullptr) {
            m_cards.at(row)->update();
        }
    }
}

void MusicExplorerView::refreshTheme()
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
    repolish(this);
    repolish(m_scroll);
    if (m_scroll != nullptr) {
        repolish(m_scroll->viewport());
    }
    repolish(m_content);
    for (AlbumCard *card : m_cards) {
        if (card != nullptr) {
            card->update();
        }
    }
    if (m_expandedPanel != nullptr) {
        repolish(m_expandedPanel);
        refreshExpandedPanelBackdrop();
    }
    m_refreshingTheme = false;
}

void MusicExplorerView::changeEvent(QEvent *event)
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
    } else if (event->type() == QEvent::ActivationChange && window()->isActiveWindow() && isVisible()) {
        // Some window managers reactivate the window without restoring keyboard
        // focus, leaving nothing focused so hjkl stop working until a click.
        // When we regain activation as the visible screen and no widget holds
        // focus, put it back on whichever panel widget last had it.
        if (QApplication::focusWidget() == nullptr) {
            if (QWidget *target = focusWidget(); target != nullptr) {
                target->setFocus(Qt::ActiveWindowFocusReason);
            }
        }
    }
}

void MusicExplorerView::keyPressEvent(QKeyEvent *event)
{
    if (event->modifiers() == Qt::NoModifier) {
        if (event->key() == Qt::Key_J || event->key() == Qt::Key_Down) {
            moveCurrentByGrid(+1, 0);
            event->accept();
            return;
        }
        if (event->key() == Qt::Key_K || event->key() == Qt::Key_P || event->key() == Qt::Key_Up) {
            moveCurrentByGrid(-1, 0);
            event->accept();
            return;
        }
        if (event->key() == Qt::Key_H || event->key() == Qt::Key_Left) {
            if (event->key() == Qt::Key_Left) {
                moveCurrentByGrid(-1, 0);
            } else if (m_expandedPanel != nullptr) {
                clearExpandedAlbum();
            } else {
                QWidget::keyPressEvent(event);
                return;
            }
            event->accept();
            return;
        }
        if (event->key() == Qt::Key_L || event->key() == Qt::Key_Right) {
            if (event->key() == Qt::Key_Right) {
                moveCurrentByGrid(+1, 0);
            } else {
                expandCurrentAlbum(true);
            }
            event->accept();
            return;
        }
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter || event->key() == Qt::Key_N) {
            expandCurrentAlbum(event->key() == Qt::Key_N);
            event->accept();
            return;
        }
        if (event->key() == Qt::Key_Space) {
            if (m_currentAlbumRow >= 0 && m_currentAlbumRow < m_albums.size()) {
                emit albumAddToQueueRequested(m_albums.at(m_currentAlbumRow).selectionKey());
            }
            event->accept();
            return;
        }
        if (event->key() == Qt::Key_A) {
            if (m_currentAlbumRow >= 0 && m_currentAlbumRow < m_albums.size()) {
                emit albumAddToPlaylistRequested(QStringList{m_albums.at(m_currentAlbumRow).selectionKey()});
            }
            event->accept();
            return;
        }
    } else if (event->modifiers() == Qt::AltModifier && event->key() == Qt::Key_Space) {
        if (m_currentAlbumRow >= 0 && m_currentAlbumRow < m_albums.size()) {
            emit albumPlayNextRequested(m_albums.at(m_currentAlbumRow).selectionKey());
        }
        event->accept();
        return;
    }
    QWidget::keyPressEvent(event);
}

void MusicExplorerView::rebuildLayout()
{
    if (m_rebuildingLayout) {
        return;
    }
    m_rebuildQueued = false;
    m_rebuildingLayout = true;
    const bool blockUpdates = isVisible();
    const QString expandedTitle = m_expandedAlbumKey;
    const QString priorTracksKey = m_inlineTracksKey;
    // Preserve keyboard focus across the teardown: clearContent() reparents and
    // hides the inline track table, which otherwise drops focus (and repaints)
    // when it was the focused widget.
    QWidget *priorFocus = QApplication::focusWidget();
    const bool tracksHadFocus = priorFocus != nullptr
        && (priorFocus == m_inlineTrackTable || m_inlineTrackTable->isAncestorOf(priorFocus));
    const bool viewHadFocus = priorFocus == this;
    if (blockUpdates) {
        m_scroll->viewport()->setUpdatesEnabled(false);
        m_content->setUpdatesEnabled(false);
    }
    clearContent();
    recomputeEffectiveMetrics();
    m_columnCount = columnCountForWidth(availableGridWidth());
    m_rows->setSpacing(m_spacing);
    m_cards.resize(m_albums.size());

    for (int first = 0; first < m_albums.size(); first += m_columnCount) {
        auto *rowWidget = new QWidget(m_content);
        auto *grid = new QGridLayout(rowWidget);
        grid->setContentsMargins(0, 0, 0, 0);
        grid->setHorizontalSpacing(m_spacing);
        grid->setVerticalSpacing(0);
        for (int column = 0; column < m_columnCount && first + column < m_albums.size(); ++column) {
            const int albumRow = first + column;
            auto *card = new AlbumCard(this, albumRow, rowWidget);
            card->setAlbum(m_albums.at(albumRow));
            card->setMetrics(m_effectiveCellWidth, m_effectiveCellHeight, m_effectiveArtSize, m_starSize, m_textAlignment);
            const QImage art = m_artByTitle.value(m_albums.at(albumRow).selectionKey());
            if (!art.isNull()) card->setArtwork(art);
            grid->addWidget(card, 0, column, Qt::AlignTop | Qt::AlignLeft);
            m_cards[albumRow] = card;
        }
        grid->setColumnStretch(m_columnCount, 1);
        m_rows->addWidget(rowWidget);
        m_gridRows.push_back(rowWidget);
        if (isVisible()) {
            rowWidget->show();
        }

        if (!expandedTitle.isEmpty()) {
            const int expanded = rowForKey(expandedTitle);
            if (expanded >= first && expanded < first + m_columnCount) {
                m_expandedPanel = new ExpandedPanel(m_content);
                m_expandedPanel->setUpdatesEnabled(false);
                m_inlineTrackTable->setUpdatesEnabled(false);
                m_expandedPanel->layout()->addWidget(m_trackFailureBanner);
                m_expandedPanel->layout()->addWidget(m_inlineTrackTable);
                m_inlineTrackTable->show();
                m_rows->addWidget(m_expandedPanel);
                m_expandedAlbumRow = expanded;
                m_expandedAlbumKey = expandedTitle;
                if (expandedTitle == priorTracksKey) {
                    m_inlineTracksKey = priorTracksKey;
                }
                refreshExpandedTracks();
                refreshExpandedPanelBackdrop();
                if (isVisible()) {
                    m_expandedPanel->show();
                }
            }
        }
    }
    m_rows->addStretch(1);
    m_rows->activate();
    m_rebuildingLayout = false;
    updateCardSelection();
    updateExpandedPanelGeometry();
    if (m_expandedPanel != nullptr) {
        m_inlineTrackTable->setUpdatesEnabled(true);
        m_expandedPanel->setUpdatesEnabled(true);
        m_expandedPanel->update();
        m_inlineTrackTable->viewport()->update();
    }
    // Restore focus to the inline tracklist if it held it before the teardown
    // (clearContent() reparents and hides it, dropping focus). The view itself
    // is never reparented, so a view that had focus keeps it without help —
    // re-setting it here would fire a spurious FocusIn that re-enters
    // setActivePanel and fights an in-progress panel transition.
    if (tracksHadFocus && !viewHadFocus && m_expandedPanel != nullptr) {
        m_inlineTrackTable->setFocus(Qt::OtherFocusReason);
    }
    if (blockUpdates) {
        m_content->setUpdatesEnabled(true);
        m_scroll->viewport()->setUpdatesEnabled(true);
        m_scroll->viewport()->update();
    }
    requestVisibleArtwork();
}

void MusicExplorerView::rebuildLayoutLater()
{
    if (m_rebuildQueued) {
        return;
    }
    m_rebuildQueued = true;
    QTimer::singleShot(0, this, [this]() {
        if (m_rebuildQueued) {
            rebuildLayout();
        }
    });
}

bool MusicExplorerView::recomputeEffectiveMetrics()
{
    const int previousCellWidth = m_effectiveCellWidth;
    const int previousCellHeight = m_effectiveCellHeight;
    const int previousArtSize = m_effectiveArtSize;
    const int width = availableGridWidth();
    if (width <= 0) {
        m_effectiveCellWidth = m_cellWidth;
        m_effectiveCellHeight = m_cellHeight;
        m_effectiveArtSize = m_artSize;
    } else {
        const int columns = columnCountForWidth(width);
        const int effectiveCellWidth = m_albums.size() > columns
            ? std::max(1, (width - ((columns - 1) * m_spacing) - 1) / columns)
            : m_cellWidth;
        const int artHorizontalPadding = m_cellWidth - m_artSize;
        const int artVerticalExtra = m_cellHeight - m_artSize;
        m_effectiveCellWidth = effectiveCellWidth;
        m_effectiveArtSize = std::max(m_artSize, effectiveCellWidth - artHorizontalPadding);
        m_effectiveCellHeight = m_effectiveArtSize + artVerticalExtra;
    }
    return previousCellWidth != m_effectiveCellWidth
        || previousCellHeight != m_effectiveCellHeight
        || previousArtSize != m_effectiveArtSize;
}

void MusicExplorerView::applySortedAlbums(const QVector<Album> &albums)
{
    m_albums = albums;
    const auto direction = m_sortDescending
        ? MusicSort::SortDirection::Descending
        : MusicSort::SortDirection::Ascending;
    std::stable_sort(m_albums.begin(), m_albums.end(),
                     MusicSort::makeComparator<Album>(m_sortField, direction, m_sortReverseGroups));
}

void MusicExplorerView::clearContent()
{
    m_trackFailureBanner->setParent(this);
    m_trackFailureBanner->clearError();
    m_inlineTrackTable->setParent(this);
    m_inlineTrackTable->hide();
    m_expandedPanel = nullptr;
    m_inlineTracksKey.clear();
    m_cards.clear();
    m_gridRows.clear();
    while (QLayoutItem *item = m_rows->takeAt(0)) {
        if (QWidget *widget = item->widget()) {
            widget->hide();
            widget->deleteLater();
        }
        delete item;
    }
}

void MusicExplorerView::recordArtworkImage(const QString &title, const QImage &image)
{
    const qint64 newBytes = static_cast<qint64>(image.sizeInBytes());
    if (const auto existing = m_artByTitle.find(title); existing != m_artByTitle.end()) {
        m_artByTitleBytes = std::max<qint64>(0, m_artByTitleBytes - static_cast<qint64>(existing.value().sizeInBytes()));
        existing.value() = image;
        m_artByTitleBytes += newBytes;
        if (const auto pos = m_artLruPos.find(title); pos != m_artLruPos.end()) {
            m_artLru.splice(m_artLru.begin(), m_artLru, pos.value());
        } else {
            m_artLru.push_front(title);
            m_artLruPos.insert(title, m_artLru.begin());
        }
    } else {
        m_artByTitle.insert(title, image);
        m_artLru.push_front(title);
        m_artLruPos.insert(title, m_artLru.begin());
        m_artByTitleBytes += newBytes;
    }
    evictArtworkToBudget(title);
}

void MusicExplorerView::evictArtworkToBudget(const QString &protectedTitle)
{
    while (m_artByTitleBytes > kDefaultArtworkMemoryBudgetBytes && m_artLru.size() > 1) {
        QString victim;
        for (auto it = m_artLru.rbegin(); it != m_artLru.rend(); ++it) {
            if (*it != protectedTitle && *it != m_expandedAlbumKey) {
                victim = *it;
                break;
            }
        }
        if (victim.isEmpty()) {
            break;
        }
        if (const auto artIt = m_artByTitle.find(victim); artIt != m_artByTitle.end()) {
            m_artByTitleBytes = std::max<qint64>(0, m_artByTitleBytes - static_cast<qint64>(artIt.value().sizeInBytes()));
            m_artByTitle.erase(artIt);
        }
        if (const auto pos = m_artLruPos.find(victim); pos != m_artLruPos.end()) {
            m_artLru.erase(pos.value());
            m_artLruPos.erase(pos);
        }
        const int row = rowForKey(victim);
        if (row >= 0 && row < m_cards.size() && m_cards.at(row) != nullptr) {
            m_cards.at(row)->setArtwork(QImage());
        }
    }
}

void MusicExplorerView::releaseArtwork()
{
    ++m_artworkGeneration;
    m_artByTitle.clear();
    m_artLru.clear();
    m_artLruPos.clear();
    m_artByTitleBytes = 0;
    for (AlbumCard *card : m_cards) {
        if (card != nullptr) {
            card->setArtwork(QImage());
        }
    }
}

void MusicExplorerView::reloadArtwork()
{
    if (m_artworkCache == nullptr || m_albums.isEmpty()) {
        return;
    }
    requestVisibleArtwork();
}

void MusicExplorerView::requestVisibleArtwork()
{
    for (int row = 0; row < m_albums.size(); ++row) {
        requestArtworkForAlbum(row);
    }
}

int MusicExplorerView::artworkRequestSize() const
{
    return ArtworkSizing::ladderSize(m_effectiveArtSize, devicePixelRatioF());
}

void MusicExplorerView::requestArtworkForAlbum(int row)
{
    if (m_artworkCache == nullptr || row < 0 || row >= m_albums.size()) return;
    const Album &album = m_albums.at(row);
    if (album.representativeDir.isEmpty()) return;
    const QString token = QStringLiteral("musicExplorer:%1").arg(kAlbumBatchTokenBase + row);
    m_artworkCache->requestArtwork(token, album.representativeDir, QString(), artworkRequestSize(), m_artworkGeneration);
}

void MusicExplorerView::setCurrentRowInternal(int row, bool ensureVisible)
{
    if (m_albums.isEmpty()) {
        m_currentAlbumRow = -1;
        updateCardSelection();
        return;
    }
    const int safe = std::clamp(row, 0, static_cast<int>(m_albums.size()) - 1);
    if (m_currentAlbumRow == safe) {
        return;
    }
    m_currentAlbumRow = safe;
    updateCardSelection();
    if (ensureVisible && safe < m_cards.size() && m_cards.at(safe) != nullptr) {
        m_scroll->ensureWidgetVisible(m_cards.at(safe), 24, 24);
    }
}

bool MusicExplorerView::placeExpandedPanelAtRow(int row)
{
    // Expand or switch the expanded album while the grid structure is intact by
    // creating/moving just the panel — the cards and their loaded artwork stay
    // put. A full rebuildLayout would destroy and recreate every card, blanking
    // all album art until the async artwork cache reloads it (a visible flash).
    if (m_columnCount <= 0 || row < 0 || row >= m_albums.size()
        || m_cards.size() != m_albums.size() || m_gridRows.isEmpty()) {
        return false;
    }
    const int gridRow = row / m_columnCount;
    if (gridRow < 0 || gridRow >= m_gridRows.size() || m_gridRows.at(gridRow) == nullptr) {
        return false;
    }

    const bool blockUpdates = isVisible();
    if (blockUpdates) {
        m_scroll->viewport()->setUpdatesEnabled(false);
        m_content->setUpdatesEnabled(false);
    }

    if (m_expandedPanel == nullptr) {
        m_expandedPanel = new ExpandedPanel(m_content);
        m_expandedPanel->setUpdatesEnabled(false);
        m_inlineTrackTable->setUpdatesEnabled(false);
        m_expandedPanel->layout()->addWidget(m_trackFailureBanner);
        m_expandedPanel->layout()->addWidget(m_inlineTrackTable);
        m_inlineTrackTable->show();
    } else {
        m_expandedPanel->setUpdatesEnabled(false);
        m_inlineTrackTable->setUpdatesEnabled(false);
        // Detach from the current slot (without destroying it) before reinserting.
        m_rows->removeWidget(m_expandedPanel);
    }

    int insertIndex = m_rows->count();
    for (int i = 0; i < m_rows->count(); ++i) {
        if (m_rows->itemAt(i)->widget() == m_gridRows.at(gridRow)) {
            insertIndex = i + 1;
            break;
        }
    }
    m_rows->insertWidget(insertIndex, m_expandedPanel);
    if (blockUpdates) {
        m_expandedPanel->show();
    }

    m_expandedAlbumRow = row;
    m_expandedAlbumKey = m_albums.at(row).selectionKey();
    refreshExpandedTracks();
    refreshExpandedPanelBackdrop();
    m_rows->activate();
    updateCardSelection();
    updateExpandedPanelGeometry();

    if (blockUpdates) {
        m_inlineTrackTable->setUpdatesEnabled(true);
        m_expandedPanel->setUpdatesEnabled(true);
        m_expandedPanel->update();
        m_inlineTrackTable->viewport()->update();
        m_content->setUpdatesEnabled(true);
        m_scroll->viewport()->setUpdatesEnabled(true);
        m_scroll->viewport()->update();
    }
    return true;
}

bool MusicExplorerView::removeExpandedPanelInPlace()
{
    // Collapse without a rebuild: drop just the panel and keep every card (and
    // its artwork) alive so the grid does not flash.
    if (m_expandedPanel == nullptr || m_cards.size() != m_albums.size() || m_gridRows.isEmpty()) {
        return false;
    }
    const bool blockUpdates = isVisible();
    if (blockUpdates) {
        m_scroll->viewport()->setUpdatesEnabled(false);
        m_content->setUpdatesEnabled(false);
    }
    m_trackFailureBanner->setParent(this);
    m_trackFailureBanner->clearError();
    m_inlineTrackTable->setParent(this);
    m_inlineTrackTable->hide();
    m_rows->removeWidget(m_expandedPanel);
    m_expandedPanel->deleteLater();
    m_expandedPanel = nullptr;
    m_expandedAlbumRow = -1;
    m_expandedAlbumKey.clear();
    m_inlineTracksKey.clear();
    setFocus(Qt::OtherFocusReason);
    m_rows->activate();
    updateCardSelection();
    if (blockUpdates) {
        m_content->setUpdatesEnabled(true);
        m_scroll->viewport()->setUpdatesEnabled(true);
        m_scroll->viewport()->update();
    }
    return true;
}

void MusicExplorerView::setExpandedAlbumRow(int row, bool focusTracks)
{
    if (row < 0 || row >= m_albums.size()) return;
    if (!placeExpandedPanelAtRow(row)) {
        m_expandedAlbumRow = row;
        m_expandedAlbumKey = m_albums.at(row).selectionKey();
        rebuildLayout();
    }
    if (focusTracks) {
        m_inlineTrackTable->setFocus(Qt::OtherFocusReason);
    }
    ensureExpandedPanelVisible();
}

void MusicExplorerView::clearExpandedAlbum()
{
    if (m_expandedAlbumKey.isEmpty() && m_expandedAlbumRow < 0) {
        return;
    }
    if (removeExpandedPanelInPlace()) {
        return;
    }
    m_expandedAlbumRow = -1;
    m_expandedAlbumKey.clear();
    m_inlineTracksKey.clear();
    m_trackFailureBanner->setParent(this);
    m_trackFailureBanner->clearError();
    m_inlineTrackTable->setParent(this);
    m_inlineTrackTable->hide();
    setFocus(Qt::OtherFocusReason);
    rebuildLayout();
}

void MusicExplorerView::refreshExpandedTracks()
{
    if (m_inlineTrackTable == nullptr || m_expandedAlbumKey.isEmpty()) return;
    const int row = m_expandedAlbumRow >= 0 && m_expandedAlbumRow < m_albums.size()
        ? m_expandedAlbumRow
        : rowForKey(m_expandedAlbumKey);
    const quint64 revision = ++m_tracksRevision;
    if (!m_trackProvider || row < 0) {
        m_trackFailureBanner->clearError();
        m_inlineTrackTable->setTracks({});
        m_inlineTracksKey.clear();
        return;
    }
    const QString title = m_expandedAlbumKey;
    if (m_inlineTracksKey != title) {
        // The table still lists the previously expanded album. Clear it before
        // its read starts, so a row cannot activate the wrong album's track.
        m_trackFailureBanner->clearError();
        m_inlineTrackTable->setTracks({});
        m_inlineTracksKey.clear();
    }
    const QPointer<MusicExplorerView> guard(this);
    m_trackProvider(m_albums.at(row), this, [guard, revision, title](Async::Result<QVector<Track>> result) {
        if (!guard || guard->m_tracksRevision != revision || guard->m_expandedAlbumKey != title) return;
        if (result.status == Async::Status::Canceled || result.status == Async::Status::Superseded) return;
        if (!result.ok()) {
            Async::recordDiagnostic(QStringLiteral("music_explorer_tracks"), result.error);
            const bool hasConfirmed = guard->m_inlineTracksKey == title && guard->m_inlineTrackTable->rowCount() > 0;
            guard->m_trackFailureBanner->showError(result.error, hasConfirmed);
            return;
        }
        guard->m_trackFailureBanner->clearError();
        guard->m_inlineTrackTable->setTracks(*result.value);
        guard->m_inlineTracksKey = title;
    });
}

void MusicExplorerView::updateTrackRating(const QString &path, int effectiveRating, bool hasUserRating,
                                          const QString &recordingSubject)
{
    if (m_inlineTrackTable != nullptr) {
        m_inlineTrackTable->updateTrackRating(path, effectiveRating, hasUserRating, recordingSubject);
    }
}

void MusicExplorerView::updateReleaseRating(const QString &releaseKey, int rating0To100, bool hasUserRating)
{
    if (releaseKey.isEmpty()) {
        return;
    }
    for (Album &album : m_sourceAlbums) {
        if (album.browseId == releaseKey || album.selectionKey() == releaseKey) {
            album.effectiveRating0To100 = rating0To100;
            album.hasUserRating = hasUserRating;
        }
    }
    for (int row = 0; row < m_albums.size(); ++row) {
        Album &album = m_albums[row];
        if (album.browseId == releaseKey || album.selectionKey() == releaseKey) {
            album.effectiveRating0To100 = rating0To100;
            album.hasUserRating = hasUserRating;
            if (row < m_cards.size() && m_cards.at(row) != nullptr) {
                m_cards.at(row)->setAlbum(album);
            }
        }
    }
}

void MusicExplorerView::updateCardSelection()
{
    for (int row = 0; row < m_cards.size(); ++row) {
        if (m_cards.at(row) == nullptr) continue;
        m_cards.at(row)->setCurrent(row == m_currentAlbumRow);
        m_cards.at(row)->setExpanded(row == m_expandedAlbumRow);
    }
}

void MusicExplorerView::showAlbumContextMenu(int row, const QPoint &globalPos)
{
    if (row < 0 || row >= m_albums.size()) return;
    const Album album = m_albums.at(row);
    QMenu menu(this);
    QAction *playNow = menu.addAction(QStringLiteral("Play album"));
    connect(playNow, &QAction::triggered, this, [this, album]() { emit albumPlayReplaceRequested(QStringList{album.selectionKey()}); });
    QAction *playNext = menu.addAction(QStringLiteral("Play next"));
    connect(playNext, &QAction::triggered, this, [this, album]() { emit albumPlayNextRequested(album.selectionKey()); });
    QAction *addQueue = menu.addAction(QStringLiteral("Add to queue"));
    connect(addQueue, &QAction::triggered, this, [this, album]() { emit albumAddToQueueRequested(album.selectionKey()); });
    if (m_queueIsPlaylistSourced) {
        QAction *playNextTemp = menu.addAction(QStringLiteral("Play next (don't save to playlist)"));
        connect(playNextTemp, &QAction::triggered, this, [this, album]() { emit albumPlayNextTemporaryRequested(album.selectionKey()); });
        QAction *addQueueTemp = menu.addAction(QStringLiteral("Add to queue (don't save to playlist)"));
        connect(addQueueTemp, &QAction::triggered, this, [this, album]() { emit albumAddToQueueTemporaryRequested(album.selectionKey()); });
    }
    QAction *addPlaylist = menu.addAction(QStringLiteral("Add album to playlist…"));
    connect(addPlaylist, &QAction::triggered, this, [this, album]() { emit albumAddToPlaylistRequested(QStringList{album.selectionKey()}); });
    QAction *startRadio = menu.addAction(QStringLiteral("Start radio from album"));
    connect(startRadio, &QAction::triggered, this, [this, album]() { emit albumStartRadioRequested(album.selectionKey()); });
    emit releaseRatingMenuRequested(menu, album.browseId, album.title);
    menu.exec(globalPos);
}

void MusicExplorerView::showBackgroundContextMenu(const QPoint &globalPos)
{
    QMenu menu(this);
    menu.setMinimumWidth(180);
    appendAlbumViewActions(menu);
    menu.exec(globalPos);
}

void MusicExplorerView::appendAlbumViewActions(QMenu &menu)
{
    QMenu *sortMenu = menu.addMenu(QStringLiteral("Sort by"));
    const struct { const char *label; MusicSort::SortField field; } sortOptions[] = {
        {"Original year", MusicSort::SortField::Year},
        {"Title (A–Z)", MusicSort::SortField::Title},
        {"Rating", MusicSort::SortField::Rating},
        {"Track count", MusicSort::SortField::TrackCount},
        {"Recently added", MusicSort::SortField::DateAdded},
    };
    for (const auto &opt : sortOptions) {
        QAction *action = sortMenu->addAction(QString::fromUtf8(opt.label));
        action->setCheckable(true);
        action->setChecked(m_sortField == opt.field);
        connect(action, &QAction::triggered, this, [this, field = opt.field]() {
            m_sortField = field;
            applyAlbumViewSettingsChanged(true);
        });
    }
    sortMenu->addSeparator();
    QAction *descAction = sortMenu->addAction(QStringLiteral("Descending"));
    descAction->setCheckable(true);
    descAction->setChecked(m_sortDescending);
    connect(descAction, &QAction::triggered, this, [this](bool checked) {
        m_sortDescending = checked;
        if (!checked) {
            m_sortReverseGroups = false;
        }
        applyAlbumViewSettingsChanged(true);
    });
    QAction *reverseGroupsAction = sortMenu->addAction(QStringLiteral("Reverse groups too"));
    reverseGroupsAction->setCheckable(true);
    reverseGroupsAction->setChecked(m_sortReverseGroups);
    reverseGroupsAction->setEnabled(m_sortDescending);
    connect(reverseGroupsAction, &QAction::triggered, this, [this](bool checked) {
        m_sortReverseGroups = checked;
        applyAlbumViewSettingsChanged(true);
    });

    QMenu *alignment = menu.addMenu(QStringLiteral("Text alignment"));
    const std::pair<QString, Qt::Alignment> alignmentOptions[] = {
        {QStringLiteral("Left"), Qt::AlignLeft},
        {QStringLiteral("Center"), Qt::AlignHCenter},
        {QStringLiteral("Right"), Qt::AlignRight},
    };
    for (const auto &[label, value] : alignmentOptions) {
        QAction *action = alignment->addAction(label);
        action->setCheckable(true);
        action->setChecked(m_textAlignment == value);
        connect(action, &QAction::triggered, this, [this, value]() {
            m_textAlignment = value;
            applyAlbumViewSettingsChanged(false);
        });
    }
}

void MusicExplorerView::applyAlbumViewSettingsChanged(bool resort)
{
    const QString currentTitle = currentAlbumKey();
    const QString expandedTitle = m_expandedAlbumKey;
    if (resort) {
        applySortedAlbums(m_sourceAlbums);
        m_currentAlbumRow = rowForKey(currentTitle);
        if (m_currentAlbumRow < 0 && !m_albums.isEmpty()) {
            m_currentAlbumRow = 0;
        }
        m_expandedAlbumRow = rowForKey(expandedTitle);
        if (m_expandedAlbumRow < 0) {
            m_expandedAlbumKey.clear();
        }
    }
    rebuildLayout();
    emit albumGridViewSettingsChanged();
}

bool MusicExplorerView::handleInlineTrackKey(QKeyEvent *event)
{
    if (event->modifiers() == Qt::NoModifier) {
        switch (event->key()) {
        case Qt::Key_J:
        case Qt::Key_N:
        case Qt::Key_Down:
            m_inlineTrackTable->moveCurrentRow(+1);
            ensureInlineTrackVisible(+1);
            event->accept();
            return true;
        case Qt::Key_K:
        case Qt::Key_P:
        case Qt::Key_Up:
            m_inlineTrackTable->moveCurrentRow(-1);
            ensureInlineTrackVisible(-1);
            event->accept();
            return true;
        case Qt::Key_H:
        case Qt::Key_Left:
        case Qt::Key_Escape:
            if (event->key() == Qt::Key_H || event->key() == Qt::Key_Left) {
                clearExpandedAlbum();
            } else {
                setFocus(Qt::OtherFocusReason);
            }
            event->accept();
            return true;
        case Qt::Key_Return:
        case Qt::Key_Enter:
            m_inlineTrackTable->activateCurrentTrack();
            event->accept();
            return true;
        case Qt::Key_Space:
            m_inlineTrackTable->addCurrentTrackToQueue();
            event->accept();
            return true;
        case Qt::Key_A:
            m_inlineTrackTable->addCurrentTrackToPlaylist();
            event->accept();
            return true;
        default:
            break;
        }
    } else if (event->modifiers() == Qt::AltModifier && event->key() == Qt::Key_Space) {
        m_inlineTrackTable->playNextCurrentTrack();
        event->accept();
        return true;
    }
    return false;
}

int MusicExplorerView::columnCountForWidth(int width) const
{
    return std::max(1, (std::max(1, width) + m_spacing) / std::max(1, m_cellWidth + m_spacing));
}

int MusicExplorerView::rowForKey(const QString &albumTitle) const
{
    if (albumTitle.isEmpty()) return -1;
    for (int row = 0; row < m_albums.size(); ++row) {
        if (m_albums.at(row).selectionKey() == albumTitle) return row;
    }
    return -1;
}

QRect MusicExplorerView::cardGeometryInContent(int row) const
{
    if (row < 0 || row >= m_cards.size() || m_cards.at(row) == nullptr) return {};
    return QRect(m_cards.at(row)->mapTo(m_content, QPoint(0, 0)), m_cards.at(row)->size());
}

QRect MusicExplorerView::cardGeometryForTests(int row) const
{
    if (row < 0 || row >= m_cards.size() || m_cards.at(row) == nullptr) return {};
    return QRect(m_cards.at(row)->mapTo(this, QPoint(0, 0)), m_cards.at(row)->size());
}

QWidget *MusicExplorerView::cardWidgetForTests(int row) const
{
    return row >= 0 && row < m_cards.size() ? m_cards.at(row) : nullptr;
}

QImage MusicExplorerView::cardArtworkForTests(int row) const
{
    return row >= 0 && row < m_cards.size() && m_cards.at(row) != nullptr
        ? m_cards.at(row)->artwork()
        : QImage();
}

int MusicExplorerView::scrollValueForTests() const
{
    return m_scroll != nullptr && m_scroll->verticalScrollBar() != nullptr
        ? m_scroll->verticalScrollBar()->value()
        : 0;
}

QColor MusicExplorerView::artTintForAlbum(const QString &albumTitle) const
{
    const QColor art = averageColor(m_artByTitle.value(albumTitle));
    return art.isValid() ? art : QColor();
}

void MusicExplorerView::updateExpandedPanelGeometry()
{
    if (m_expandedPanel == nullptr) {
        return;
    }
    m_rows->activate();
    const QRect card = cardGeometryInContent(m_expandedAlbumRow);
    if (!card.isEmpty()) {
        m_expandedPanel->setPointerX(card.center().x() - m_expandedPanel->x());
    }
    refreshExpandedPanelBackdrop();
}

void MusicExplorerView::refreshExpandedPanelBackdrop()
{
    const QColor tint = artTintForAlbum(m_expandedAlbumKey);
    if (m_expandedPanel != nullptr) {
        m_expandedPanel->setTint(tint);
    }
    applyExpandedTrackPalette(tint);
}

void MusicExplorerView::applyExpandedTrackPalette(const QColor &tint)
{
    if (m_inlineTrackTable == nullptr) {
        return;
    }

    const QPalette appPalette = palette();
    const bool dark = appPalette.color(QPalette::Window).lightness() < 128;
    const QColor rowBase = expandedPanelPrimaryColor(appPalette, tint);
    QColor alternate = expandedPanelAlternateColor(appPalette, tint);
    alternate.setAlpha(rowBase.alpha());
    // Reuse the even-row zebra shade for the header so it tracks the album tint
    // instead of standing out as a flat opaque bar like the main tracklist's.
    const QColor header = alternate;
    const QColor highlight = appPalette.color(QPalette::Highlight);
    TrackTableRowStyle rowStyle;
    rowStyle.enabled = true;
    rowStyle.primary = rowBase;
    rowStyle.alternate = alternate;
    rowStyle.hover = blend(rowBase, highlight, dark ? 0.14 : 0.10);
    rowStyle.playing = blend(rowBase, highlight, dark ? 0.22 : 0.16);
    rowStyle.selected = blend(rowBase, highlight, dark ? 0.34 : 0.24);
    rowStyle.inactiveSelected = blend(rowBase, highlight, dark ? 0.18 : 0.12);
    rowStyle.text = appPalette.color(QPalette::Text);
    rowStyle.selectedText = appPalette.color(QPalette::Text);
    QPalette tablePalette = appPalette;
    tablePalette.setColor(QPalette::Base, rowBase);
    tablePalette.setColor(QPalette::AlternateBase, alternate);
    tablePalette.setColor(QPalette::Window, rowBase);
    tablePalette.setColor(QPalette::Button, header);
    m_inlineTrackTable->setPalette(tablePalette);
    m_inlineTrackTable->setRowStyle(rowStyle);
    m_inlineTrackTable->viewport()->setPalette(tablePalette);
    m_inlineTrackTable->viewport()->setAutoFillBackground(true);
    m_inlineTrackTable->horizontalHeader()->setPalette(tablePalette);
    m_inlineTrackTable->horizontalHeader()->viewport()->setPalette(tablePalette);
    m_inlineTrackTable->viewport()->update();
    m_inlineTrackTable->horizontalHeader()->viewport()->update();
}

void MusicExplorerView::ensureExpandedPanelVisible()
{
    if (m_scroll == nullptr || m_expandedPanel == nullptr || m_scroll->verticalScrollBar() == nullptr) {
        return;
    }

    m_rows->activate();
    QScrollBar *bar = m_scroll->verticalScrollBar();
    const QRect panelRect(m_expandedPanel->mapTo(m_content, QPoint(0, 0)), m_expandedPanel->size());
    if (panelRect.isEmpty()) {
        return;
    }

    constexpr int margin = 8;
    const int viewportHeight = std::max(1, m_scroll->viewport()->height());
    const int viewportTop = bar->value();
    const int viewportBottom = viewportTop + viewportHeight;
    int desired = viewportTop;

    if (panelRect.height() + margin * 2 >= viewportHeight) {
        if (panelRect.top() < viewportTop || panelRect.bottom() > viewportBottom) {
            desired = panelRect.top() - margin;
        }
    } else if (panelRect.top() - margin < viewportTop) {
        desired = panelRect.top() - margin;
    } else if (panelRect.bottom() + margin > viewportBottom) {
        desired = panelRect.bottom() + margin - viewportHeight;
    }

    desired = std::clamp(desired, bar->minimum(), bar->maximum());
    if (desired != bar->value()) {
        bar->setValue(desired);
    }
}

void MusicExplorerView::ensureInlineTrackVisible(int direction)
{
    if (m_scroll == nullptr || m_inlineTrackTable == nullptr || m_scroll->verticalScrollBar() == nullptr) {
        return;
    }
    if (m_inlineTrackTable->model() == nullptr || m_inlineTrackTable->currentRow() < 0) {
        return;
    }

    QScrollBar *bar = m_scroll->verticalScrollBar();
    const int row = m_inlineTrackTable->currentRow();
    int y = m_inlineTrackTable->horizontalHeader() != nullptr && !m_inlineTrackTable->horizontalHeader()->isHidden()
        ? m_inlineTrackTable->horizontalHeader()->height()
        : 0;
    for (int i = 0; i < row; ++i) {
        y += std::max(1, m_inlineTrackTable->rowHeight(i));
    }
    const int selectedRowHeight = std::max(1, m_inlineTrackTable->rowHeight(row));
    const QPoint rowTopLeft = m_inlineTrackTable->mapTo(m_content, QPoint(0, y));
    const QRect contentRow(rowTopLeft, QSize(m_inlineTrackTable->viewport()->width(), selectedRowHeight));
    const int rowHeight = std::max(1, contentRow.height());
    const int padding = std::max(0, m_inlineTrackTable->navigationScrollPadding()) * rowHeight;
    const int viewportHeight = std::max(1, m_scroll->viewport()->height());
    const int viewportTop = bar->value();
    const int viewportBottom = viewportTop + viewportHeight;
    int desired = viewportTop;

    if (direction > 0 && contentRow.bottom() + padding > viewportBottom) {
        desired = contentRow.bottom() + padding - viewportHeight + 1;
    } else if (direction < 0 && contentRow.top() - padding < viewportTop) {
        desired = contentRow.top() - padding;
    } else if (direction == 0) {
        if (contentRow.top() < viewportTop) {
            desired = contentRow.top();
        } else if (contentRow.bottom() > viewportBottom) {
            desired = contentRow.bottom() - viewportHeight + 1;
        }
    }

    desired = std::clamp(desired, bar->minimum(), bar->maximum());
    if (desired != bar->value()) {
        bar->setValue(desired);
    }
}

int MusicExplorerView::availableGridWidth() const
{
    if (m_scroll == nullptr || m_rows == nullptr) {
        return m_cellWidth;
    }
    const QMargins margins = m_rows->contentsMargins();
    return std::max(1, m_scroll->viewport()->width() - margins.left() - margins.right());
}
