#pragma once

#include "native/EventLoop.h"

#include <systemd/sd-bus.h>

#include <algorithm>
#include <climits>
#include <cstdint>
#include <ctime>
#include <poll.h>
#include <sys/epoll.h>

namespace muzaiten::core {

// Drives an sd_bus connection on a muzaiten::native::EventLoop using epoll FD
// watches and a single-shot NativeTimer for sd-bus timeouts. Does not take
// ownership of the sd_bus pointer; detach before closing the bus.
class SdBusLoopDriver final {
public:
    SdBusLoopDriver() = default;
    ~SdBusLoopDriver() { detach(); }

    SdBusLoopDriver(const SdBusLoopDriver &) = delete;
    SdBusLoopDriver &operator=(const SdBusLoopDriver &) = delete;

    bool attach(muzaiten::native::EventLoop &loop, sd_bus *bus)
    {
        detach();
        if (bus == nullptr) {
            return false;
        }
        const int fd = sd_bus_get_fd(bus);
        if (fd < 0) {
            return false;
        }
        m_loop = &loop;
        m_bus = bus;
        m_fd = fd;
        m_alive.reset();
        m_timeoutTimer.setLoop(&loop);
        m_timeoutTimer.setSingleShot(true);
        const auto token = m_alive.token();
        m_timeoutTimer.onTimeout([this, token]() {
            if (token.alive()) {
                process();
            }
        });

        const uint32_t initialEvents = pollToEpoll(sd_bus_get_events(bus));
        m_watchedEvents = initialEvents;
        if (!m_loop->addFd(m_fd, initialEvents, [this, token](uint32_t) {
                if (token.alive()) {
                    process();
                }
            })) {
            m_loop = nullptr;
            m_bus = nullptr;
            m_fd = -1;
            return false;
        }
        m_fdRegistered = true;
        updateWatch();
        return true;
    }

    void detach()
    {
        m_alive.invalidate();
        m_timeoutTimer.stop();
        if (m_fdRegistered && m_loop != nullptr && m_fd >= 0) {
            m_loop->removeFd(m_fd);
        }
        m_fdRegistered = false;
        m_watchedEvents = 0;
        m_fd = -1;
        m_bus = nullptr;
        m_loop = nullptr;
    }

    void process()
    {
        if (m_processing || m_bus == nullptr) {
            return;
        }
        m_processing = true;
        const auto token = m_alive.token();
        for (;;) {
            if (!token.alive() || m_bus == nullptr) {
                break;
            }
            const int r = sd_bus_process(m_bus, nullptr);
            if (!token.alive() || m_bus == nullptr) {
                break;
            }
            if (r < 0) {
                detach();
                break;
            }
            if (r == 0) {
                break;
            }
        }
        m_processing = false;
        if (token.alive() && m_bus != nullptr) {
            updateWatch();
        }
    }

    void flush()
    {
        if (m_bus == nullptr || m_processing) {
            return;
        }
        process();
    }

private:
    static uint32_t pollToEpoll(int pollEvents) noexcept
    {
        if (pollEvents < 0) {
            return 0;
        }
        uint32_t ev = 0;
        if ((pollEvents & POLLIN) != 0) {
            ev |= EPOLLIN;
        }
        if ((pollEvents & POLLOUT) != 0) {
            ev |= EPOLLOUT;
        }
        return ev;
    }

    void updateWatch()
    {
        if (m_bus == nullptr || m_loop == nullptr || !m_fdRegistered) {
            return;
        }
        const int events = sd_bus_get_events(m_bus);
        if (events < 0) {
            detach();
            return;
        }
        const uint32_t epollEvents = pollToEpoll(events);
        if (epollEvents != m_watchedEvents) {
            m_watchedEvents = epollEvents;
            m_loop->updateFd(m_fd, epollEvents);
        }

        uint64_t timeoutUsec = UINT64_MAX;
        const int tr = sd_bus_get_timeout(m_bus, &timeoutUsec);
        if (tr < 0 || timeoutUsec == UINT64_MAX) {
            m_timeoutTimer.stop();
            return;
        }
        struct timespec ts {};
        if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
            m_timeoutTimer.start(0);
            return;
        }
        const uint64_t nowUsec = static_cast<uint64_t>(ts.tv_sec) * 1000000ULL
                               + static_cast<uint64_t>(ts.tv_nsec) / 1000ULL;
        if (timeoutUsec <= nowUsec) {
            m_timeoutTimer.start(0);
            return;
        }
        const uint64_t diffMs = (timeoutUsec - nowUsec + 999ULL) / 1000ULL;
        const int clampedMs = static_cast<int>(std::min<uint64_t>(diffMs, static_cast<uint64_t>(INT_MAX)));
        m_timeoutTimer.start(clampedMs);
    }

    muzaiten::native::EventLoop *m_loop = nullptr;
    sd_bus *m_bus = nullptr;
    int m_fd = -1;
    uint32_t m_watchedEvents = 0;
    bool m_fdRegistered = false;
    bool m_processing = false;
    muzaiten::native::NativeTimer m_timeoutTimer;
    muzaiten::native::AliveGuard m_alive;
};

} // namespace muzaiten::core
