#pragma once

#include <QObject>
#include <QPointer>
#include <QSocketNotifier>
#include <QTimer>

#include <systemd/sd-bus.h>

#include <algorithm>
#include <climits>
#include <cstdint>
#include <ctime>
#include <memory>
#include <poll.h>

namespace muzaiten::native_qt {

// Drives an sd_bus connection on a QObject's thread event loop using
// QSocketNotifier (read/write) and a single-shot QTimer for sd-bus timeouts.
// Does not take ownership of the sd_bus pointer; detach before closing the bus.
class SdBusQtDriver final {
public:
    SdBusQtDriver() = default;
    ~SdBusQtDriver() { detach(); }

    SdBusQtDriver(const SdBusQtDriver &) = delete;
    SdBusQtDriver &operator=(const SdBusQtDriver &) = delete;

    bool attach(QObject *owner, sd_bus *bus)
    {
        detach();
        if (!owner || !bus) {
            return false;
        }
        const int fd = sd_bus_get_fd(bus);
        if (fd < 0) {
            return false;
        }
        m_owner = owner;
        m_bus = bus;
        m_readNotifier = std::make_unique<QSocketNotifier>(fd, QSocketNotifier::Read);
        m_writeNotifier = std::make_unique<QSocketNotifier>(fd, QSocketNotifier::Write);
        m_timeoutTimer = std::make_unique<QTimer>();
        m_timeoutTimer->setSingleShot(true);

        QObject::connect(m_readNotifier.get(), &QSocketNotifier::activated, owner, [this] { process(); });
        QObject::connect(m_writeNotifier.get(), &QSocketNotifier::activated, owner, [this] { process(); });
        QObject::connect(m_timeoutTimer.get(), &QTimer::timeout, owner, [this] { process(); });

        updateWatch();
        return true;
    }

    void detach()
    {
        m_bus = nullptr;
        m_owner.clear();
        if (m_readNotifier) {
            m_readNotifier->setEnabled(false);
            m_readNotifier.reset();
        }
        if (m_writeNotifier) {
            m_writeNotifier->setEnabled(false);
            m_writeNotifier.reset();
        }
        if (m_timeoutTimer) {
            m_timeoutTimer->stop();
            m_timeoutTimer.reset();
        }
    }

    void process()
    {
        if (m_processing || !m_bus || !m_owner) {
            return;
        }
        m_processing = true;
        QPointer<QObject> alive(m_owner);
        for (;;) {
            if (!m_bus || !alive) {
                break;
            }
            const int r = sd_bus_process(m_bus, nullptr);
            if (!alive || !m_bus) {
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
        if (alive && m_bus) {
            updateWatch();
        }
    }

    void flush()
    {
        if (!m_bus || !m_owner) {
            return;
        }
        if (m_processing) {
            return;
        }
        process();
    }

private:
    void updateWatch()
    {
        if (!m_bus || !m_readNotifier || !m_writeNotifier || !m_timeoutTimer) {
            return;
        }
        const int events = sd_bus_get_events(m_bus);
        if (events < 0) {
            detach();
            return;
        }
        m_readNotifier->setEnabled((events & POLLIN) != 0);
        m_writeNotifier->setEnabled((events & POLLOUT) != 0);

        uint64_t timeoutUsec = UINT64_MAX;
        const int tr = sd_bus_get_timeout(m_bus, &timeoutUsec);
        if (tr < 0 || timeoutUsec == UINT64_MAX) {
            m_timeoutTimer->stop();
            return;
        }
        struct timespec ts {};
        if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
            m_timeoutTimer->start(0);
            return;
        }
        const uint64_t nowUsec = static_cast<uint64_t>(ts.tv_sec) * 1000000ULL
                               + static_cast<uint64_t>(ts.tv_nsec) / 1000ULL;
        if (timeoutUsec <= nowUsec) {
            m_timeoutTimer->start(0);
            return;
        }
        const uint64_t diffMs = (timeoutUsec - nowUsec + 999ULL) / 1000ULL;
        const int clampedMs = static_cast<int>(std::min<uint64_t>(diffMs, static_cast<uint64_t>(INT_MAX)));
        m_timeoutTimer->start(clampedMs);
    }

    QPointer<QObject> m_owner;
    sd_bus *m_bus = nullptr;
    std::unique_ptr<QSocketNotifier> m_readNotifier;
    std::unique_ptr<QSocketNotifier> m_writeNotifier;
    std::unique_ptr<QTimer> m_timeoutTimer;
    bool m_processing = false;
};

} // namespace muzaiten::native_qt
