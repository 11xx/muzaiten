#include "playback/SourceOpenCheck.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>

namespace {
std::atomic<int> running{0};

void touch(const std::string &path)
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return;
    // The head holds what a demuxer reads first.
    std::array<char, 64 * 1024> head;
    [[maybe_unused]] const auto count = ::read(fd, head.data(), head.size());
    ::close(fd);
}
}

struct SourceOpenCheck::State {
    std::mutex mutex;
    std::condition_variable answered;
    // Guarded by mutex. The owner outlives it, so the thread posts only while set.
    muzaiten::native::EventLoop *owner = nullptr;
    std::function<void()> done;
    bool finished = false;
};

SourceOpenCheck::SourceOpenCheck(muzaiten::native::EventLoop &owner, std::function<void()> ready)
    : m_owner(owner)
    , m_ready(std::move(ready))
{
}

SourceOpenCheck::~SourceOpenCheck() { cancel(); }

bool SourceOpenCheck::start(std::string path)
{
    cancel();
    auto state = std::make_shared<State>();
    if (running.load() >= kMaxWaiting) {
        // Storage is not answering at all. The caller's own limit ends the wait.
        m_state = std::move(state);
        return false;
    }
    ++running;
    try {
        std::thread([state, path = std::move(path)] {
            ::pthread_setname_np(::pthread_self(), "mzt-source-open");
            touch(path);
            {
                std::scoped_lock lock(state->mutex);
                state->finished = true;
                if (state->owner) state->owner->post(std::move(state->done));
            }
            state->answered.notify_all();
            --running;
        }).detach();
    } catch (const std::system_error &) {
        --running;
        return true;
    }

    std::unique_lock lock(state->mutex);
    if (state->answered.wait_for(lock, kPrompt, [&] { return state->finished; })) return true;
    state->owner = &m_owner;
    state->done = [this, state, alive = m_alive.token()] {
        if (!alive) return;
        // A dropped check has no say, and a later one has a state of its own.
        if (m_state != state) return;
        m_state.reset();
        m_ready();
    };
    m_state = std::move(state);
    return false;
}

void SourceOpenCheck::cancel()
{
    const auto state = std::exchange(m_state, nullptr);
    if (!state) return;
    std::scoped_lock lock(state->mutex);
    state->owner = nullptr;
    state->done = nullptr;
}
