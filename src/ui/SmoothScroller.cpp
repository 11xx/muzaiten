#include "ui/SmoothScroller.h"

#include <QAbstractScrollArea>
#include <QApplication>
#include <QEvent>
#include <QScreen>
#include <QScrollBar>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>

namespace {

constexpr double kDecayPerSec = 18.5;
constexpr double kSnapThresholdPx = 0.5;
constexpr int kDefaultFallbackNotchPx = 108;

} // namespace

SmoothScrollDriver::SmoothScrollDriver(Hooks hooks, QObject *parent)
    : QObject(parent)
    , m_hooks(std::move(hooks))
{
    m_timer.setTimerType(Qt::PreciseTimer);
    connect(&m_timer, &QTimer::timeout, this, &SmoothScrollDriver::step);
}

int SmoothScrollDriver::tickIntervalMs() const
{
    qreal hz = 60.0;
    if (const QScreen *screen = QGuiApplication::primaryScreen()) {
        if (screen->refreshRate() >= 50.0) {
            hz = std::clamp(screen->refreshRate(), 60.0, 144.0);
        }
    }
    return std::max(6, static_cast<int>(std::floor(1000.0 / hz)));
}

bool SmoothScrollDriver::applyWheelDelta(double deltaPixels, bool immediate)
{
    if (!m_hooks.range || !m_hooks.value || !m_hooks.setValue || deltaPixels == 0.0) {
        return false;
    }
    const auto [minVal, maxVal] = m_hooks.range();
    if (maxVal <= minVal) {
        cancel();
        return false;
    }

    const int live = m_hooks.value();
    if (immediate) {
        cancel();
        const int next = std::clamp(static_cast<int>(std::lround(live + deltaPixels)), minVal, maxVal);
        if (next == live) {
            return false;
        }
        m_applying = true;
        m_hooks.setValue(next);
        m_applying = false;
        return true;
    }

    if (!m_timer.isActive()) {
        m_current = static_cast<double>(live);
        m_target = static_cast<double>(live);
        m_clock.start();
    } else {
        // Keep base synced if range shrunk underneath.
        m_current = std::clamp(m_current, static_cast<double>(minVal), static_cast<double>(maxVal));
        m_target = std::clamp(m_target, static_cast<double>(minVal), static_cast<double>(maxVal));
    }

    const double desired = std::clamp(m_target + deltaPixels, static_cast<double>(minVal), static_cast<double>(maxVal));
    if (std::abs(desired - m_current) < kSnapThresholdPx && live == static_cast<int>(std::lround(desired))) {
        return false;
    }

    m_target = desired;
    if (!m_timer.isActive()) {
        m_timer.start(tickIntervalMs());
    }
    // Apply a tiny immediate initial nudge so the first frame responds without waiting one interval.
    step();
    return true;
}

void SmoothScrollDriver::cancel()
{
    if (m_timer.isActive()) {
        m_timer.stop();
    }
}

void SmoothScrollDriver::step()
{
    if (!m_hooks.range || !m_hooks.value || !m_hooks.setValue) {
        cancel();
        return;
    }
    const auto [minVal, maxVal] = m_hooks.range();
    if (maxVal <= minVal) {
        cancel();
        return;
    }

    m_target = std::clamp(m_target, static_cast<double>(minVal), static_cast<double>(maxVal));
    const qint64 elapsedNs = m_clock.nsecsElapsed();
    m_clock.restart();
    const double dt = std::clamp(static_cast<double>(elapsedNs) / 1e9, 0.004, 0.050);
    const double alpha = 1.0 - std::exp(-kDecayPerSec * dt);
    const double diff = m_target - m_current;

    if (std::abs(diff) <= kSnapThresholdPx) {
        m_current = m_target;
        m_timer.stop();
    } else {
        m_current += diff * alpha;
        if (std::abs(m_target - m_current) <= kSnapThresholdPx) {
            m_current = m_target;
            m_timer.stop();
        }
    }

    const int next = std::clamp(static_cast<int>(std::lround(m_current)), minVal, maxVal);
    if (next != m_hooks.value()) {
        m_applying = true;
        m_hooks.setValue(next);
        m_applying = false;
    }
}

SmoothScroller *SmoothScroller::install(QAbstractScrollArea *area, Qt::Orientation orientation,
                                        std::function<int()> notchPixels)
{
    if (!area || !area->viewport()) {
        return nullptr;
    }
    return new SmoothScroller(area, orientation, std::move(notchPixels));
}

SmoothScroller::SmoothScroller(QAbstractScrollArea *area, Qt::Orientation orientation,
                               std::function<int()> notchPixels)
    : QObject(area)
    , m_area(area)
    , m_bar(orientation == Qt::Horizontal ? area->horizontalScrollBar() : area->verticalScrollBar())
    , m_orientation(orientation)
    , m_notchPixels(std::move(notchPixels))
{
    SmoothScrollDriver::Hooks hooks;
    hooks.range = [this]() -> std::pair<int, int> {
        if (!m_bar) return {0, 0};
        return {m_bar->minimum(), m_bar->maximum()};
    };
    hooks.value = [this]() -> int {
        return m_bar ? m_bar->value() : 0;
    };
    hooks.setValue = [this](int v) {
        if (m_bar) m_bar->setValue(v);
    };
    m_driver = new SmoothScrollDriver(std::move(hooks), this);

    if (m_bar) {
        connect(m_bar, &QScrollBar::valueChanged, this, [this](int) {
            if (m_driver && !m_driver->isApplyingStep()) {
                m_driver->cancel();
            }
        });
    }
    area->viewport()->installEventFilter(this);
}

void SmoothScroller::cancel()
{
    if (m_driver) {
        m_driver->cancel();
    }
}

bool SmoothScroller::eventFilter(QObject *watched, QEvent *event)
{
    if (!m_area || watched != m_area->viewport() || event->type() != QEvent::Wheel || !m_bar) {
        return QObject::eventFilter(watched, event);
    }

    auto *we = static_cast<QWheelEvent *>(event);
    if (we->modifiers().testFlag(Qt::ControlModifier)) {
        return false;
    }

    const QPoint pixel = we->pixelDelta();
    const QPoint angle = we->angleDelta();
    const bool shiftHeld = we->modifiers().testFlag(Qt::ShiftModifier);

    int axisPixel = 0;
    int axisAngle = 0;
    if (m_orientation == Qt::Horizontal) {
        if (pixel.x() != 0 || angle.x() != 0) {
            axisPixel = pixel.x();
            axisAngle = angle.x();
        } else if (shiftHeld && (pixel.y() != 0 || angle.y() != 0)) {
            axisPixel = pixel.y();
            axisAngle = angle.y();
        } else {
            return false;
        }
    } else {
        if (shiftHeld && m_area->horizontalScrollBar() && m_area->horizontalScrollBar()->maximum() > 0) {
            return false;
        }
        axisPixel = pixel.y();
        axisAngle = angle.y();
    }

    if (axisPixel == 0 && axisAngle == 0) {
        return false;
    }

    if (m_bar->maximum() <= m_bar->minimum()) {
        return false;
    }

    const bool isPrecisionTouchpad = axisPixel != 0 && we->phase() != Qt::NoScrollPhase;
    double deltaPx = 0.0;
    if (axisPixel != 0) {
        deltaPx = -static_cast<double>(axisPixel);
    } else {
        int notchPx = m_notchPixels ? m_notchPixels() : 0;
        if (notchPx <= 0) {
            const int lines = std::max(1, QApplication::wheelScrollLines());
            const int step = std::max(24, m_bar->singleStep());
            notchPx = std::clamp(lines * step, 48, 220);
        }
        if (notchPx <= 0) notchPx = kDefaultFallbackNotchPx;
        deltaPx = -(static_cast<double>(axisAngle) / 120.0) * notchPx;
    }

    if (m_driver->applyWheelDelta(deltaPx, isPrecisionTouchpad)) {
        we->accept();
        return true;
    }
    return false;
}
