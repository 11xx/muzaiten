#pragma once

#include "native/EventLoop.h"

#include <QObject>
#include <QSocketNotifier>
#include <QTimer>

#include <memory>

namespace muzaiten::core {

// Temporary transition bridge that owns a muzaiten::native::EventLoop and pumps
// it on the current Qt QCoreApplication thread via QSocketNotifier and a single
// wake QTimer. Allows migrating components onto EventLoop while QCoreApplication
// still owns the outer loop.
class QtEventLoopBridge {
public:
    QtEventLoopBridge()
        : notifier_(loop_.pollFd(), QSocketNotifier::Read)
        , scope_(&loop_)
    {
        timer_.setSingleShot(true);
        QObject::connect(&notifier_, &QSocketNotifier::activated, &notifier_, [this]() { pump(); });
        QObject::connect(&timer_, &QTimer::timeout, &timer_, [this]() { pump(); });
        rescheduleTimer(false);
    }

    ~QtEventLoopBridge()
    {
        notifier_.setEnabled(false);
        timer_.stop();
    }

    QtEventLoopBridge(const QtEventLoopBridge &) = delete;
    QtEventLoopBridge &operator=(const QtEventLoopBridge &) = delete;
    QtEventLoopBridge(QtEventLoopBridge &&) = delete;
    QtEventLoopBridge &operator=(QtEventLoopBridge &&) = delete;

    [[nodiscard]] muzaiten::native::EventLoop &loop() noexcept { return loop_; }
    [[nodiscard]] const muzaiten::native::EventLoop &loop() const noexcept { return loop_; }

    void pump()
    {
        constexpr int kMaxPumpDepth = 16;
        if (pumpDepth_ >= kMaxPumpDepth) {
            return;
        }
        ++pumpDepth_;
        bool hitLimit = true;
        {
            struct DepthGuard {
                QtEventLoopBridge *self;
                bool *hitLimit;
                ~DepthGuard()
                {
                    --self->pumpDepth_;
                    self->rescheduleTimer(*hitLimit);
                }
            } guard{this, &hitLimit};

            muzaiten::native::EventLoopScope loopGuard(&loop_);
            constexpr int kMaxDrainIterations = 64;
            for (int i = 0; i < kMaxDrainIterations; ++i) {
                if (!loop_.runOnce(0)) {
                    hitLimit = false;
                    break;
                }
            }
        }
    }

private:
    void rescheduleTimer(bool forceImmediate)
    {
        if (forceImmediate) {
            timer_.start(0);
            return;
        }
        const int nextMs = loop_.nextTimeoutMs();
        if (nextMs < 0) {
            timer_.stop();
        } else {
            timer_.start(nextMs);
        }
    }

    muzaiten::native::EventLoop loop_;
    QSocketNotifier notifier_;
    QTimer timer_;
    muzaiten::native::EventLoopScope scope_;
    int pumpDepth_ = 0;
};

// Returns EventLoop::current() if already bound on this thread; otherwise
// lazily creates and binds a per-thread QtEventLoopBridge when a Qt event
// dispatcher is active on this thread (or a thread-local EventLoop fallback).
muzaiten::native::EventLoop &currentOrQtBridgedEventLoop();

// Transition helper: invokes fn on context's Qt thread if context is still alive,
// or posts fn onto fallbackLoop when context is nullptr.
void postToQtContext(QObject *context, muzaiten::native::EventLoop &fallbackLoop,
                     muzaiten::native::EventLoop::Task fn);

} // namespace muzaiten::core
