#pragma once

#include <QElapsedTimer>
#include <QObject>
#include <QPointer>
#include <QTimer>

#include <functional>
#include <utility>

class QAbstractScrollArea;
class QScrollBar;
class QWheelEvent;

// Frame-time-independent ease-out wheel animator over a virtual integer pixel axis.
// Runs at screen refresh rate only while a glide is active (0% idle CPU).
// Precision trackpad pixelDelta events bypass animation for 1:1 immediate feel.
class SmoothScrollDriver final : public QObject {
    Q_OBJECT

public:
    struct Hooks {
        std::function<std::pair<int, int>()> range;
        std::function<int()> value;
        std::function<void(int)> setValue;
        std::function<int()> notchPixels;
    };

    explicit SmoothScrollDriver(Hooks hooks, QObject *parent = nullptr);

    // Feeds a wheel delta (positive = scroll down/right, negative = scroll up/left).
    // When immediate is true (precision touchpad pixelDelta), applies directly without lag.
    bool applyWheelDelta(double deltaPixels, bool immediate = false);

    // Cancels any running glide without modifying the current position.
    void cancel();

    bool isActive() const { return m_timer.isActive(); }
    bool isApplyingStep() const { return m_applying; }

private:
    void step();
    int tickIntervalMs() const;

    Hooks m_hooks;
    QTimer m_timer;
    QElapsedTimer m_clock;
    double m_current = 0.0;
    double m_target = 0.0;
    bool m_applying = false;
};

// Attaches smooth pixel wheel scrolling to a QAbstractScrollArea along one axis.
// Ignores Ctrl+Wheel (preserving zoom handlers) and cancels immediately when the
// scrollbar is moved externally (thumb drag, keyboard navigation, programmatic jump).
class SmoothScroller final : public QObject {
    Q_OBJECT

public:
    static SmoothScroller *install(QAbstractScrollArea *area,
                                   Qt::Orientation orientation = Qt::Vertical,
                                   std::function<int()> notchPixels = {});

    void cancel();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    SmoothScroller(QAbstractScrollArea *area, Qt::Orientation orientation,
                   std::function<int()> notchPixels);

    QPointer<QAbstractScrollArea> m_area;
    QPointer<QScrollBar> m_bar;
    Qt::Orientation m_orientation = Qt::Vertical;
    std::function<int()> m_notchPixels;
    SmoothScrollDriver *m_driver = nullptr;
};
