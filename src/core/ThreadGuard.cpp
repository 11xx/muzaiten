#include "core/ThreadGuard.h"

#include <atomic>
#include <cassert>
#include <thread>

namespace {
std::atomic<std::thread::id> guiThread{};
}

void ThreadGuard::markGuiThread()
{
    guiThread.store(std::this_thread::get_id(), std::memory_order_release);
}

bool ThreadGuard::onGuiThread()
{
    const auto marked = guiThread.load(std::memory_order_acquire);
    return marked != std::thread::id{} && marked == std::this_thread::get_id();
}

void ThreadGuard::assertNotGui(const char *operation)
{
    (void)operation;
    assert(!onGuiThread() && "Runtime work must run outside the GUI thread");
}
