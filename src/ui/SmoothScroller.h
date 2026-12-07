#pragma once

#include <QElapsedTimer>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <QVector>

#include <functional>
#include <utility>

class QAbstractScrollArea;
class QScrollBar;
class QWheelEvent;

// Frame-time-independent smooth wheel animator over a virtual integer pixel axis.
// Uses superposed finite-stop velocity steps (exponential decay transitioning to a
// linear deceleration knee) so consecutive wheel notches blend continuously and settle
// cleanly without sluggish tail creep. Runs at screen refresh rate only while a glide
// is active (0% idle CPU). Precision trackpad pixelDelta events bypass animation for
// 1:1 immediate feel.
class SmoothScrollDriver final : public QObject {
    Q_OBJECT

public:
    struct Hooks {
        std::function<std::pair<int, int>()> range;
        std::function<int()> value;
        std::function<void(int)> setValue;
        std::function<int()> notchPixels;
    };

    struct WheelDelta {
        double pixels = 0.0;
        bool immediate = false;
    };

    static constexpr double kWheelStepBasePx = 192.0;
    static constexpr double kWheelFrictionPerSec = 10.0;
    static constexpr double kWheelStopSec = 0.30;

    static int defaultWheelStepPixels();
    static bool isPrecisionPixelWheel(const QWheelEvent *event, int axisPixel, int axisAngle);
    static WheelDelta wheelEventDelta(const QWheelEvent *event, int axisPixel, int axisAngle, int notchPx = 0);
    static double stepProgress(double frictionPerSec, double stopSec, double elapsedSec);

    explicit SmoothScrollDriver(Hooks hooks, QObject *parent = nullptr);

    // Feeds a wheel delta (positive = scroll down/right, negative = scroll up/left).
    // When immediate is true (precision touchpad pixelDelta), applies directly without lag.
    bool applyWheelDelta(double deltaPixels, bool immediate = false);

    // Deterministic step advance for unit tests (in seconds).
    void advanceBy(double dtSec);

    // Cancels any running glide without modifying the current position.
    void cancel();

    bool isActive() const { return m_timer.isActive(); }
    bool isApplyingStep() const { return m_applying; }

private:
    struct Step {
        double elapsedSec = 0.0;
        double distance = 0.0;
        double gone = 0.0;
    };

    void step();
    void advanceInternal(double dtSec);
    double pendingDistance() const;
    int tickIntervalMs() const;

    Hooks m_hooks;
    QTimer m_timer;
    QElapsedTimer m_clock;
    double m_position = 0.0;
    QVector<Step> m_steps;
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
