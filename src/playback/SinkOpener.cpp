#include "playback/SinkOpener.h"

#include <gst/gst.h>

#include <condition_variable>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

#include <pthread.h>

struct SinkOpener::State {
    std::mutex mutex;
    std::condition_variable answered;
    // Guarded by mutex. The owner outlives it, so the thread posts only while set.
    muzaiten::native::EventLoop *owner = nullptr;
    std::function<void()> done;
    bool finished = false;
    bool abandoned = false;
    // Only compared. The thread holds the reference.
    const GstElement *sink = nullptr;
};

SinkOpener::SinkOpener(muzaiten::native::EventLoop &owner, std::function<void()> ready)
    : m_owner(owner)
    , m_ready(std::move(ready))
{
}

SinkOpener::~SinkOpener() { cancel(); }

bool SinkOpener::open(GstElement *sink)
{
    if (sink && sink == m_answered) return true;
    if (m_state && m_state->sink == sink) return false;
    cancel();
    if (!sink || GST_STATE(sink) >= GST_STATE_READY) return true;
    auto state = std::make_shared<State>();
    state->sink = sink;
    gst_object_ref(sink);
    try {
        std::thread([state, sink] {
            ::pthread_setname_np(::pthread_self(), "mzt-sink-open");
            if (gst_element_set_state(sink, GST_STATE_READY) == GST_STATE_CHANGE_FAILURE)
                gst_element_set_state(sink, GST_STATE_NULL);
            bool abandoned = false;
            {
                std::scoped_lock lock(state->mutex);
                state->finished = true;
                abandoned = state->abandoned;
                if (state->owner) state->owner->post(std::move(state->done));
            }
            state->answered.notify_all();
            if (abandoned) gst_element_set_state(sink, GST_STATE_NULL);
            gst_object_unref(sink);
        }).detach();
    } catch (const std::system_error &) {
        gst_object_unref(sink);
        return true;
    }

    std::unique_lock lock(state->mutex);
    if (state->answered.wait_for(lock, kPrompt, [&] { return state->finished; })) return true;
    state->owner = &m_owner;
    state->done = [this, state, alive = m_alive.token()] {
        // A forgotten sink has no say, and a later one has a state of its own.
        if (!alive || m_state != state) return;
        m_state.reset();
        m_answered = state->sink;
        m_ready();
        if (alive) m_answered = nullptr;
    };
    m_state = std::move(state);
    return false;
}

void SinkOpener::cancel()
{
    const auto state = std::exchange(m_state, nullptr);
    if (!state) return;
    std::scoped_lock lock(state->mutex);
    state->owner = nullptr;
    state->done = nullptr;
    state->abandoned = true;
}
