#pragma once

#include "native/EventLoop.h"

#include <functional>
#include <future>
#include <string>
#include <thread>

namespace muzaiten::domain {

struct PortableReadGate;

// One registration per frontend read lane. The lane releases its reusable
// handles after earlier reads finish, then serves queued reads after WAL restore.
class PortableReadLane final {
public:
    PortableReadLane(std::string file, std::function<void()> closeIdle,
                     muzaiten::native::EventLoop *loop = nullptr);
    ~PortableReadLane();

    PortableReadLane(const PortableReadLane &) = delete;
    PortableReadLane &operator=(const PortableReadLane &) = delete;

private:
    friend class PortableReadBarrier;
    friend struct PortableReadGate;
    std::string file;
    std::function<void()> closeIdle;
    std::thread::id ownerThread;
    muzaiten::native::EventLoop *ownerLoop = nullptr;
    muzaiten::native::AliveGuard alive;
};

class PortableReadBarrier final {
public:
    explicit PortableReadBarrier(std::string file);
    ~PortableReadBarrier();

private:
    std::string file;
    std::promise<void> resume;
};

}
