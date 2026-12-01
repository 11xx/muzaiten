#include "ui/OverlayScrollBar.h"

#include <QAbstractScrollArea>
#include <QEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QResizeEvent>
#include <QScrollBar>

OverlayScrollBar::OverlayScrollBar(QAbstractScrollArea *area, Qt::Orientation orientation, QWidget *parent)
    : QWidget(parent != nullptr ? parent : area)
    , m_area(area)
    , m_scrollBar(orientation == Qt::Horizontal ? area->horizontalScrollBar() : area->verticalScrollBar())
    , m_orientation(orientation)
{
    // The widget is purely visual; all mouse interaction is handled via the
    // viewport event filter so the widget never intercepts viewport events.
    setAttribute(Qt::WA_TransparentForMouseEvents, true);
    setAttribute(Qt::WA_NoSystemBackground, true);

    // Hide the native scrollbar so the viewport uses the full span.
    if (m_orientation == Qt::Horizontal) {
        area->setProperty("_muzaitenOverlayHScroll", true);
        area->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    } else {
        area->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    }

    // Receive mouse and resize events from the viewport.
    area->viewport()->setMouseTracking(true);
    area->viewport()->installEventFilter(this);

    reposition();
    raise();

    connect(m_scrollBar, &QScrollBar::valueChanged, this, QOverload<>::of(&QWidget::update));
    connect(m_scrollBar, &QScrollBar::rangeChanged, this, [this](int, int) { update(); });
}

void OverlayScrollBar::install(QAbstractScrollArea *area, Qt::Orientation orientation)
{
    // Parented to the scroll area (not its viewport): a viewport child would be
    // blitted along with the content on every scroll, making the handle flicker.
    new OverlayScrollBar(area, orientation);
}

// ---------------------------------------------------------------------------
// Geometry
// ---------------------------------------------------------------------------

void OverlayScrollBar::reposition()
{
    const QRect vr = m_area->viewport()->geometry();
    if (m_orientation == Qt::Horizontal) {
        setGeometry(vr.x(), vr.y() + vr.height() - ghostZone, vr.width(), ghostZone);
    } else {
        setGeometry(vr.x() + vr.width() - ghostZone, vr.y(), ghostZone, vr.height());
    }
    raise();
}

int OverlayScrollBar::viewportSpan() const
{
    return m_orientation == Qt::Horizontal ? m_area->viewport()->width() : m_area->viewport()->height();
}

bool OverlayScrollBar::isScrollable() const
{
    return m_scrollBar->minimum() < m_scrollBar->maximum();
}

// Returns the handle rect in widget coordinates.
QRect OverlayScrollBar::handleRect() const
{
    const int span = viewportSpan();
    const int minimum = m_scrollBar->minimum();
    const int maximum = m_scrollBar->maximum();
    const int total = maximum - minimum;
    const int pageStep = m_scrollBar->pageStep();

    if (total <= 0 || pageStep <= 0) {
        return m_orientation == Qt::Horizontal
            ? QRect(0, ghostZone - handleWidth, span, handleWidth)
            : QRect(ghostZone - handleWidth, 0, handleWidth, span);
    }

    const int fullRange = total + pageStep;
    const int len = std::max(handleMinLen, static_cast<int>(qint64(span) * pageStep / fullRange));
    const int track = span - len;
    const int offset = track <= 0 ? 0 : static_cast<int>(qint64(track) * (m_scrollBar->value() - minimum) / total);
    return m_orientation == Qt::Horizontal
        ? QRect(offset, ghostZone - handleWidth, len, handleWidth)
        : QRect(ghostZone - handleWidth, offset, handleWidth, len);
}

// ---------------------------------------------------------------------------
// Painting
// ---------------------------------------------------------------------------

void OverlayScrollBar::paintEvent(QPaintEvent *)
{
    // Keep geometry synced to the live viewport before drawing, so painted
    // bounds never lag behind a resize that arrived out of order.
    reposition();

    // Nothing to show when the content fits the viewport, even while hovered.
    if (!isScrollable()) {
        return;
    }

    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);

    const QRect hr = handleRect();

    if (m_hovered || m_dragging) {
        // Bright rounded handle while the ghost zone is active
        QColor color = palette().color(QPalette::Highlight);
        color.setAlpha(m_dragging ? 220 : 170);
        painter.setBrush(color);
        painter.setPen(Qt::NoPen);
        painter.drawRoundedRect(hr, 4, 4);
    } else {
        // Faint hairline at the handle position (idle indicator)
        QColor color = palette().color(QPalette::Mid);
        color.setAlpha(70);
        if (m_orientation == Qt::Horizontal) {
            painter.fillRect(QRect(hr.left(), ghostZone - 2, hr.width(), 2), color);
        } else {
            painter.fillRect(QRect(ghostZone - 2, hr.top(), 2, hr.height()), color);
        }
    }
}

void OverlayScrollBar::changeEvent(QEvent *event)
{
    if (event->type() == QEvent::PaletteChange
        || event->type() == QEvent::ApplicationPaletteChange
        || event->type() == QEvent::StyleChange
        || event->type() == QEvent::ThemeChange) {
        update();
    }
    QWidget::changeEvent(event);
}

// ---------------------------------------------------------------------------
// Hover state
// ---------------------------------------------------------------------------

void OverlayScrollBar::setHovered(bool hovered)
{
    if (m_hovered == hovered) {
        return;
    }
    m_hovered = hovered;
    update();
}

// ---------------------------------------------------------------------------
// Viewport event filter
// ---------------------------------------------------------------------------

bool OverlayScrollBar::eventFilter(QObject *watched, QEvent *event)
{
    if (watched != m_area->viewport()) {
        return QWidget::eventFilter(watched, event);
    }

    switch (event->type()) {
    case QEvent::Resize:
        reposition();
        break;

    case QEvent::MouseButtonPress: {
        auto *mouse = static_cast<QMouseEvent *>(event);
        if (!m_dragging && m_hovered && isScrollable() && mouse->button() == Qt::LeftButton) {
            const QPoint local = m_orientation == Qt::Horizontal
                ? QPoint(mouse->pos().x(), mouse->pos().y() - (m_area->viewport()->height() - ghostZone))
                : QPoint(mouse->pos().x() - (m_area->viewport()->width() - ghostZone), mouse->pos().y());
            if (handleRect().contains(local)) {
                m_dragging = true;
                m_dragStartPos = m_orientation == Qt::Horizontal ? mouse->pos().x() : mouse->pos().y();
                m_dragStartValue = m_scrollBar->value();
                m_dragTrack = viewportSpan()
                    - (m_orientation == Qt::Horizontal ? handleRect().width() : handleRect().height());
                update();
                return true; // eat: don't pass click to content beneath the handle
            }
        }
        break;
    }

    case QEvent::MouseButtonRelease: {
        if (m_dragging) {
            m_dragging = false;
            update();
            return true;
        }
        break;
    }

    case QEvent::MouseMove: {
        auto *mouse = static_cast<QMouseEvent *>(event);
        if (m_dragging) {
            if (!(mouse->buttons() & Qt::LeftButton)) {
                // Button released somewhere we never saw the release; stop.
                m_dragging = false;
                update();
                break;
            }
            const int curPos = m_orientation == Qt::Horizontal ? mouse->pos().x() : mouse->pos().y();
            const int delta = curPos - m_dragStartPos;
            const int total = m_scrollBar->maximum() - m_scrollBar->minimum();
            if (m_dragTrack > 0 && total > 0) {
                m_scrollBar->setValue(std::clamp(
                    m_dragStartValue + static_cast<int>(qint64(delta) * total / m_dragTrack),
                    m_scrollBar->minimum(),
                    m_scrollBar->maximum()));
            }
            update();
            return true; // eat during drag so content doesn't get spurious hovers
        }
        const bool inGhostZone = isScrollable()
            && (m_orientation == Qt::Horizontal
                ? mouse->pos().y() >= m_area->viewport()->height() - ghostZone
                : mouse->pos().x() >= m_area->viewport()->width() - ghostZone);
        if (inGhostZone != m_hovered) {
            setHovered(inGhostZone);
        }
        break;
    }

    case QEvent::Leave:
        // Don't abort an in-progress drag: like a real scrollbar, dragging
        // continues (via the press's implicit mouse grab) until the button is
        // released, even if the cursor strays off the viewport. Only the idle
        // hover indicator is cleared here.
        setHovered(false);
        break;

    default:
        break;
    }

    return QWidget::eventFilter(watched, event);
}
