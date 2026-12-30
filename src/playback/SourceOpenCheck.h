#pragma once

#include "native/EventLoop.h"

#include <chrono>
#include <functional>
#include <memory>
#include <string>

// Opens a local file on a thread of its own before GStreamer does so on the
// caller's. A disk that has to spin up first, or a network share that is gone,
// then holds up that thread instead of the player.
//
// A system call on dead storage cannot be interrupted. A check that is dropped
// leaves its thread to end by itself, and the next one does not wait for it.
// The owner makes every call. Only the check's own thread touches the file.
class SourceOpenCheck final {
public:
    // How long start() waits for storage that answers at once.
    static constexpr std::chrono::milliseconds kPrompt{15};
    // Threads that may wait for storage at once. A check past the limit stays
    // pending without one.
    static constexpr int kMaxWaiting = 16;

    SourceOpenCheck(muzaiten::native::EventLoop &owner, std::function<void()> ready);
    ~SourceOpenCheck();

    SourceOpenCheck(const SourceOpenCheck &) = delete;
    SourceOpenCheck &operator=(const SourceOpenCheck &) = delete;

    // Drops an earlier check. Returns true when the file can be opened now,
    // also when the storage answered with an error: whoever opens the file
    // reports that. Otherwise pending() holds until ready is called.
    bool start(std::string path);
    void cancel();
    [[nodiscard]] bool pending() const noexcept { return m_state != nullptr; }

private:
    struct State;
    muzaiten::native::EventLoop &m_owner;
    std::function<void()> m_ready;
    std::shared_ptr<State> m_state;
    muzaiten::native::AliveGuard m_alive;
};
