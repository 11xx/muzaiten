#include "ui/SmoothScroller.h"

#include <QAbstractScrollArea>
#include <QApplication>
#include <QEvent>
#include <QInputDevice>
#include <QScreen>
#include <QScrollBar>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>

namespace {

constexpr double kMinStepDeltaPx = 0.25;
constexpr double kInitialNudgeSec = 0.008;

double glidePath(double friction, double stopSec, double t)
{
    const double held = std::min(stopSec, 1.0 / friction);
    const double knee = stopSec - held;
    const double t1 = std::min(t, knee);
    const double u = std::max(0.0, std::min(t, stopSec) - knee);
    return (1.0 - std::exp(-friction * t1)) / friction
        + std::exp(-friction * knee) * (u - (u * u) / (2.0 * held));
}

} // namespace

int SmoothScrollDriver::defaultWheelStepPixels()
{
    const int lines = std::max(1, QApplication::wheelScrollLines());
    return std::max(1, static_cast<int>(std::lround(kWheelStepBasePx * (static_cast<double>(lines) / 3.0))));
}

bool SmoothScrollDriver::isPrecisionPixelWheel(const QWheelEvent *event, int axisPixel, int axisAngle)
{
    if (!event || axisPixel == 0) {
        return false;
    }
    if (event->phase() != Qt::NoScrollPhase) {
        return true;
    }
    if (event->source() == Qt::MouseEventSynthesizedBySystem) {
        return true;
    }
    if (const QInputDevice *dev = event->device();
        dev != nullptr && dev->type() == QInputDevice::DeviceType::TouchPad) {
        return true;
    }
    return axisAngle == 0;
}

SmoothScrollDriver::WheelDelta SmoothScrollDriver::wheelEventDelta(
    const QWheelEvent *event, int axisPixel, int axisAngle, int notchPx)
{
    if (!event || (axisPixel == 0 && axisAngle == 0)) {
        return {};
    }

    // Wayland populates pixelDelta alongside angleDelta even for discrete mouse
    // wheels (from wl_pointer.axis). Only touchpads and continuous scroll
    // gestures (or events lacking angleDelta) consume pixelDelta directly;
    // discrete mouse wheels always scale angleDelta by the wheel step.
    if (isPrecisionPixelWheel(event, axisPixel, axisAngle)) {
        const bool immediate = event->phase() != Qt::NoScrollPhase
            || event->source() == Qt::MouseEventSynthesizedBySystem
            || (event->device() != nullptr
                && event->device()->type() == QInputDevice::DeviceType::TouchPad);
        return {-static_cast<double>(axisPixel), immediate};
    }

    const int stepPx = notchPx > 0 ? notchPx : defaultWheelStepPixels();
    return {-(static_cast<double>(axisAngle) / 120.0) * static_cast<double>(stepPx), false};
}

double SmoothScrollDriver::stepProgress(double frictionPerSec, double stopSec, double elapsedSec)
{
    if (elapsedSec <= 0.0) {
        return 0.0;
    }
    if (stopSec <= 0.0 || elapsedSec >= stopSec) {
        return 1.0;
    }
    if (frictionPerSec <= 0.0) {
        return std::clamp(elapsedSec / stopSec, 0.0, 1.0);
    }
    const double full = glidePath(frictionPerSec, stopSec, stopSec);
    if (full <= 0.0) {
        return 1.0;
    }
    return std::clamp(glidePath(frictionPerSec, stopSec, elapsedSec) / full, 0.0, 1.0);
}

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

double SmoothScrollDriver::pendingDistance() const
{
    double sum = 0.0;
    for (const Step &s : m_steps) {
        sum += s.distance * (1.0 - s.gone);
    }
    return sum;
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

    const bool wasActive = m_timer.isActive();
    if (!wasActive) {
        m_position = static_cast<double>(live);
        m_steps.clear();
        m_clock.start();
    } else {
        const double elapsedSec = std::clamp(static_cast<double>(m_clock.nsecsElapsed()) / 1e9, 0.0, 0.050);
        m_clock.restart();
        if (elapsedSec > 0.0) {
            advanceInternal(elapsedSec);
        }
        m_position = std::clamp(m_position, static_cast<double>(minVal), static_cast<double>(maxVal));
    }

    const double projected = m_position + pendingDistance();
    const double clampedTarget = std::clamp(projected + deltaPixels,
                                            static_cast<double>(minVal),
                                            static_cast<double>(maxVal));
    const double clampedDelta = clampedTarget - projected;
    if (std::abs(clampedDelta) < kMinStepDeltaPx) {
        return !m_steps.isEmpty();
    }

    m_steps.append(Step{0.0, clampedDelta, 0.0});
    if (!m_timer.isActive()) {
        m_timer.start(tickIntervalMs());
    }
    if (!wasActive) {
        // Apply a small initial advance so the first notch responds on the current frame.
        advanceInternal(kInitialNudgeSec);
    }
    return true;
}

void SmoothScrollDriver::cancel()
{
    if (m_timer.isActive()) {
        m_timer.stop();
    }
    m_steps.clear();
}

void SmoothScrollDriver::advanceBy(double dtSec)
{
    if (dtSec <= 0.0 || m_steps.isEmpty()) {
        return;
    }
    advanceInternal(dtSec);
}

void SmoothScrollDriver::step()
{
    if (m_steps.isEmpty()) {
        m_timer.stop();
        return;
    }
    const qint64 elapsedNs = m_clock.nsecsElapsed();
    m_clock.restart();
    const double dt = std::clamp(static_cast<double>(elapsedNs) / 1e9, 0.002, 0.050);
    advanceInternal(dt);
}

void SmoothScrollDriver::advanceInternal(double dtSec)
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

    double delta = 0.0;
    qsizetype writeIdx = 0;
    for (qsizetype i = 0; i < m_steps.size(); ++i) {
        Step s = m_steps[i];
        s.elapsedSec += dtSec;
        const double nextGone = stepProgress(kWheelFrictionPerSec, kWheelStopSec, s.elapsedSec);
        delta += s.distance * (nextGone - s.gone);
        s.gone = nextGone;
        if (s.elapsedSec < kWheelStopSec && s.gone < 1.0 - 1e-9) {
            m_steps[writeIdx++] = s;
        }
    }
    m_steps.resize(writeIdx);

    m_position = std::clamp(m_position + delta, static_cast<double>(minVal), static_cast<double>(maxVal));
    if (m_steps.isEmpty()) {
        m_timer.stop();
    }

    const int next = std::clamp(static_cast<int>(std::lround(m_position)), minVal, maxVal);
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

    const int notchPx = m_notchPixels ? m_notchPixels() : 0;
    const SmoothScrollDriver::WheelDelta wheel =
        SmoothScrollDriver::wheelEventDelta(we, axisPixel, axisAngle, notchPx);
    if (wheel.pixels == 0.0) {
        return false;
    }

    if (m_driver->applyWheelDelta(wheel.pixels, wheel.immediate)) {
        we->accept();
        return true;
    }
    return false;
}
