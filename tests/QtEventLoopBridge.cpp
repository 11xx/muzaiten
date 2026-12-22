#include "QtEventLoopBridge.h"

#include <QAbstractEventDispatcher>
#include <QCoreApplication>
#include <QMetaObject>
#include <QThread>

#include <mutex>

namespace muzaiten::test_support {

namespace {

struct MainBridgeHolder {
    std::mutex mutex;
    std::unique_ptr<QtEventLoopBridge> bridge;
    bool postRoutineRegistered = false;
};

MainBridgeHolder &mainBridgeHolder()
{
    static MainBridgeHolder holder;
    return holder;
}

void cleanupMainQtEventLoopBridge()
{
    auto &holder = mainBridgeHolder();
    std::unique_ptr<QtEventLoopBridge> toDestroy;
    {
        std::scoped_lock lock(holder.mutex);
        toDestroy = std::move(holder.bridge);
        holder.postRoutineRegistered = false;
    }
    toDestroy.reset();
}

struct ThreadBridgeSlot {
    std::unique_ptr<QtEventLoopBridge> bridge;
    QMetaObject::Connection finishedConn;

    ~ThreadBridgeSlot()
    {
        if (finishedConn) {
            QObject::disconnect(finishedConn);
        }
        bridge.reset();
    }
};

muzaiten::native::EventLoop *qtEventLoopFallback()
{
    if (auto *cur = muzaiten::native::EventLoop::current()) {
        return cur;
    }

    if (auto *app = QCoreApplication::instance(); app != nullptr && QThread::currentThread() == app->thread()) {
        auto &holder = mainBridgeHolder();
        {
            std::scoped_lock lock(holder.mutex);
            if (holder.bridge != nullptr) {
                return &holder.bridge->loop();
            }
            if (!holder.postRoutineRegistered) {
                qAddPostRoutine(cleanupMainQtEventLoopBridge);
                holder.postRoutineRegistered = true;
            }
        }

        auto created = std::make_unique<QtEventLoopBridge>();
        auto *loopPtr = &created->loop();
        {
            std::scoped_lock lock(holder.mutex);
            holder.bridge = std::move(created);
        }
        return loopPtr;
    }

    if (QAbstractEventDispatcher::instance() != nullptr) {
        thread_local ThreadBridgeSlot slot;
        if (!slot.bridge) {
            slot.bridge = std::make_unique<QtEventLoopBridge>();
            if (auto *thread = QThread::currentThread()) {
                slot.finishedConn = QObject::connect(thread, &QThread::finished, thread, []() {
                    // Destroy on the worker thread before its event dispatcher exits.
                    slot.bridge.reset();
                }, Qt::DirectConnection);
            }
        }
        return &slot.bridge->loop();
    }

    thread_local muzaiten::native::EventLoop fallbackLoop;
    return &fallbackLoop;
}

struct QtEventLoopFallbackRegistrar {
    QtEventLoopFallbackRegistrar() noexcept
    {
        muzaiten::native::EventLoop::setFallbackProvider(&qtEventLoopFallback);
    }
};

[[maybe_unused]] const QtEventLoopFallbackRegistrar kRegisterQtEventLoopFallback{};

} // namespace

} // namespace muzaiten::test_support
