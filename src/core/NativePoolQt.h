#pragma once

#include "native/ThreadPool.h"

#include <QMetaObject>
#include <QObject>

#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <utility>

namespace muzaiten::native_qt {

// Lifetime guard that lets a background thread safely post a queued callback to
// a QObject living on any QThread without racing against concurrent destruction.
struct TargetGuard {
    std::mutex mutex;
    QObject *target = nullptr;
    QMetaObject::Connection destroyConn;
};

inline std::shared_ptr<TargetGuard> makeTargetGuard(QObject *context)
{
    auto guard = std::make_shared<TargetGuard>();
    if (!context) {
        return guard;
    }
    guard->target = context;
    guard->destroyConn = QObject::connect(
        context, &QObject::destroyed, context,
        [guard]() {
            std::scoped_lock lock(guard->mutex);
            guard->target = nullptr;
            guard->destroyConn = {};
        },
        Qt::DirectConnection);
    return guard;
}

template <class Fn>
void postToTarget(const std::shared_ptr<TargetGuard> &guard, Fn &&fn)
{
    if (!guard) {
        return;
    }
    std::scoped_lock lock(guard->mutex);
    if (!guard->target) {
        return;
    }
    QMetaObject::invokeMethod(
        guard->target,
        [guard, fn = std::forward<Fn>(fn)]() mutable {
            QMetaObject::Connection conn;
            {
                std::scoped_lock innerLock(guard->mutex);
                if (!guard->target) {
                    return;
                }
                conn = guard->destroyConn;
                guard->destroyConn = {};
            }
            if (conn) {
                QObject::disconnect(conn);
            }
            fn();
        },
        Qt::QueuedConnection);
}

// Dispatches workFn on the given native ThreadPool and delivers its result to
// context's thread. If context is destroyed before delivery, doneFn is destroyed
// on context's thread and never invoked.
template <class WorkFn, class DoneFn>
void runOnPool(muzaiten::native::ThreadPool &pool, QObject *context, WorkFn &&workFn, DoneFn &&doneFn)
{
    if (!context) {
        return;
    }
    using Result = std::invoke_result_t<std::decay_t<WorkFn>>;
    using StoredDone = std::decay_t<DoneFn>;

    struct State {
        std::mutex mutex;
        QObject *target = nullptr;
        QMetaObject::Connection destroyConn;
        std::unique_ptr<StoredDone> done;
    };

    auto state = std::make_shared<State>();
    state->target = context;
    state->done = std::make_unique<StoredDone>(std::forward<DoneFn>(doneFn));
    state->destroyConn = QObject::connect(
        context, &QObject::destroyed, context,
        [state]() {
            std::unique_ptr<StoredDone> discard;
            {
                std::scoped_lock lock(state->mutex);
                state->target = nullptr;
                state->destroyConn = {};
                discard = std::move(state->done);
            }
        },
        Qt::DirectConnection);

    pool.submitDetached([state, work = std::forward<WorkFn>(workFn)]() mutable {
        if constexpr (std::is_void_v<Result>) {
            work();
            std::scoped_lock lock(state->mutex);
            if (!state->target) {
                return;
            }
            QMetaObject::invokeMethod(
                state->target,
                [state]() mutable {
                    QMetaObject::Connection conn;
                    std::unique_ptr<StoredDone> callback;
                    {
                        std::scoped_lock innerLock(state->mutex);
                        if (!state->target) {
                            return;
                        }
                        conn = state->destroyConn;
                        state->destroyConn = {};
                        callback = std::move(state->done);
                    }
                    if (conn) {
                        QObject::disconnect(conn);
                    }
                    if (callback) {
                        (*callback)();
                    }
                },
                Qt::QueuedConnection);
        } else {
            auto result = work();
            std::scoped_lock lock(state->mutex);
            if (!state->target) {
                return;
            }
            QMetaObject::invokeMethod(
                state->target,
                [state, result = std::move(result)]() mutable {
                    QMetaObject::Connection conn;
                    std::unique_ptr<StoredDone> callback;
                    {
                        std::scoped_lock innerLock(state->mutex);
                        if (!state->target) {
                            return;
                        }
                        conn = state->destroyConn;
                        state->destroyConn = {};
                        callback = std::move(state->done);
                    }
                    if (conn) {
                        QObject::disconnect(conn);
                    }
                    if (callback) {
                        (*callback)(std::move(result));
                    }
                },
                Qt::QueuedConnection);
        }
    });
}

template <class WorkFn, class DoneFn>
void runOnGlobalPool(QObject *context, WorkFn &&workFn, DoneFn &&doneFn)
{
    runOnPool(muzaiten::native::ThreadPool::global(), context, std::forward<WorkFn>(workFn),
              std::forward<DoneFn>(doneFn));
}

} // namespace muzaiten::native_qt
