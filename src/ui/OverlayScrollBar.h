#pragma once

#include <QWidget>

class QAbstractScrollArea;
class QScrollBar;

// Floating scrollbar overlay: attaches to a QAbstractScrollArea, hides the
// native scrollbar along the requested orientation, and floats a zero-gutter
// indicator over the viewport's right (vertical) or bottom (horizontal) edge.
//
// Idle:    a faint 2px hairline showing the approximate handle position.
// Hovered: a bright rounded handle when the cursor enters a ghostZone-wide
//          strip on that edge. Dragging the handle scrolls the view.
//
// The overlay is parented to area and manages its own lifetime.
class OverlayScrollBar final : public QWidget {
    Q_OBJECT

public:
    // Attaches a vertical or horizontal overlay to area and hides the native scrollbar.
    explicit OverlayScrollBar(QAbstractScrollArea *area, Qt::Orientation orientation = Qt::Vertical,
                              QWidget *parent = nullptr);

    // Convenience factory: OverlayScrollBar::install(this) or OverlayScrollBar::install(this, Qt::Horizontal).
    static void install(QAbstractScrollArea *area, Qt::Orientation orientation = Qt::Vertical);

protected:
    void paintEvent(QPaintEvent *event) override;
    void changeEvent(QEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void reposition();
    QRect handleRect() const;
    void setHovered(bool hovered);
    int viewportSpan() const;
    bool isScrollable() const;

    QAbstractScrollArea *m_area = nullptr;
    QScrollBar *m_scrollBar = nullptr;
    Qt::Orientation m_orientation = Qt::Vertical;

    // px from the right/bottom viewport edge that triggers the hover/expand state
    static constexpr int ghostZone = 16;
    // visible handle thickness when expanded
    static constexpr int handleWidth = 10;
    // minimum handle length in px
    static constexpr int handleMinLen = 28;

    bool m_hovered = false;
    bool m_dragging = false;
    int m_dragStartPos = 0;   // cursor coordinate along scroll axis in viewport coords
    int m_dragStartValue = 0; // scrollbar value when drag began
    int m_dragTrack = 0;      // (viewport span - handle length) at drag start
};
