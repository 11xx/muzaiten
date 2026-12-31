#pragma once

#include "native/EventLoop.h"

#include <chrono>
#include <functional>
#include <memory>

typedef struct _GstElement GstElement;

// Opens the audio device of a sink on a thread of its own, before the pipeline
// does so on the caller's. A device that wakes slowly, or a sound server that
// does not answer, then holds up that thread instead of the player.
//
// The pipeline finds the sink open and leaves it so. When opening fails, the
// sink is closed again, and the pipeline tries itself and reports the error.
// The owner makes every call. The thread keeps the sink alive until it is done.
class SinkOpener final {
public:
    // How long open() waits for a device that answers at once.
    static constexpr std::chrono::milliseconds kPrompt{30};

    SinkOpener(muzaiten::native::EventLoop &owner, std::function<void()> ready);
    ~SinkOpener();

    SinkOpener(const SinkOpener &) = delete;
    SinkOpener &operator=(const SinkOpener &) = delete;

    // Returns true when the pipeline can go on now. Otherwise pending() holds
    // until ready is called. Asking again for the same sink starts nothing new,
    // and ready itself is always told to go on.
    bool open(GstElement *sink);
    // Forgets the sink. Its thread closes it again and ends by itself.
    void cancel();
    [[nodiscard]] bool pending() const noexcept { return m_state != nullptr; }

private:
    struct State;
    muzaiten::native::EventLoop &m_owner;
    std::function<void()> m_ready;
    std::shared_ptr<State> m_state;
    // The sink that ready is being called for.
    const GstElement *m_answered = nullptr;
    muzaiten::native::AliveGuard m_alive;
};
