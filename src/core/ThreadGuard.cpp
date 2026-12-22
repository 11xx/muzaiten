#include "core/ThreadGuard.h"

#include <QtGlobal>
#include <atomic>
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
    Q_ASSERT_X(!onGuiThread(), operation, "Runtime work must run outside the GUI thread");
    Q_UNUSED(operation);
}
