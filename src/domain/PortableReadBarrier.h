#pragma once

#include "native/EventLoop.h"

#include <QString>
#include <functional>
#include <future>
#include <thread>

namespace muzaiten::domain {

struct PortableReadGate;

// One registration per frontend read lane. The lane releases its reusable
// handles after earlier reads finish, then serves queued reads after WAL restore.
class PortableReadLane final {
public:
    PortableReadLane(QString file, std::function<void()> closeIdle,
                     muzaiten::native::EventLoop *loop = nullptr);
    ~PortableReadLane();

    PortableReadLane(const PortableReadLane &) = delete;
    PortableReadLane &operator=(const PortableReadLane &) = delete;

private:
    friend class PortableReadBarrier;
    friend struct PortableReadGate;
    QString file;
    std::function<void()> closeIdle;
    std::thread::id ownerThread;
    muzaiten::native::EventLoop *ownerLoop = nullptr;
    muzaiten::native::AliveGuard alive;
};

class PortableReadBarrier final {
public:
    explicit PortableReadBarrier(QString file);
    ~PortableReadBarrier();

private:
    QString file;
    std::promise<void> resume;
};

}
