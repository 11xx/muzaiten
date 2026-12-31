#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>

// Acknowledged delivery between a scan producer and the thread that commits
// its batches. At most `limit` emitted batches await their receiver's release,
// one unless the producer says otherwise. The producer builds the next one
// meanwhile, so a stalled receiver never holds the whole scan. Closing the gate (cancel, receiver failure or
// teardown) wakes a waiting producer directly and abandons undelivered work.
class ScanDelivery final {
public:
    struct State {
        bool inFlight = false;
        bool waiting = false;
        bool closed = false;
        bool failed = false;
        int emitted = 0;
        int released = 0;
    };

    // Producer: claims the slot for the next batch. False once the gate is
    // closed or cancel is set; the batch must then not be emitted.
    bool acquire(const std::atomic_bool &cancel, int limit = 1);
    // Producer: waits until the receiver has released every emitted batch.
    // False when the gate closed or cancel was set before that happened.
    bool drain(const std::atomic_bool &cancel);
    // Receiver: the emitted batch is committed or deliberately skipped.
    void release();
    void close(bool failed = false);
    State state() const;

private:
    bool waitForSlot(std::unique_lock<std::mutex> &lock, const std::atomic_bool &cancel, int limit);

    mutable std::mutex m_mutex;
    std::condition_variable m_changed;
    State m_state;
};
