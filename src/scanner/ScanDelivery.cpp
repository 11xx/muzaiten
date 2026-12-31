#include "scanner/ScanDelivery.h"

#include <chrono>

bool ScanDelivery::waitForSlot(std::unique_lock<std::mutex> &lock, const std::atomic_bool &cancel, int limit)
{
    const auto full = [&] { return m_state.emitted - m_state.released >= limit; };
    m_state.waiting = full();
    // The timeout re-checks cancel, which is an atomic flag the gate cannot be
    // notified about; close() and release() wake the wait directly.
    while (full() && !m_state.closed && !cancel.load()) {
        m_changed.wait_for(lock, std::chrono::milliseconds(100));
    }
    m_state.waiting = false;
    return !m_state.closed && !cancel.load();
}

bool ScanDelivery::acquire(const std::atomic_bool &cancel, int limit)
{
    std::unique_lock lock(m_mutex);
    if (!waitForSlot(lock, cancel, limit)) {
        return false;
    }
    m_state.inFlight = true;
    ++m_state.emitted;
    return true;
}

bool ScanDelivery::drain(const std::atomic_bool &cancel)
{
    std::unique_lock lock(m_mutex);
    return waitForSlot(lock, cancel, 1);
}

void ScanDelivery::release()
{
    std::lock_guard lock(m_mutex);
    if (m_state.inFlight) {
        ++m_state.released;
        m_state.inFlight = m_state.released != m_state.emitted;
    }
    m_changed.notify_all();
}

void ScanDelivery::close(bool failed)
{
    std::lock_guard lock(m_mutex);
    m_state.closed = true;
    m_state.failed = m_state.failed || failed;
    m_changed.notify_all();
}

ScanDelivery::State ScanDelivery::state() const
{
    std::lock_guard lock(m_mutex);
    return m_state;
}
