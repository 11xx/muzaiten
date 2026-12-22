#pragma once

#include "native/EventLoop.h"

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
        rescheduleTimer();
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
        if (pumping_) {
            return;
        }
        pumping_ = true;
        muzaiten::native::EventLoopScope guard(&loop_);
        constexpr int kMaxDrainIterations = 64;
        for (int i = 0; i < kMaxDrainIterations; ++i) {
            if (!loop_.runOnce(0)) {
                break;
            }
        }
        pumping_ = false;
        rescheduleTimer();
    }

private:
    void rescheduleTimer()
    {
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
    bool pumping_ = false;
};

} // namespace muzaiten::core
