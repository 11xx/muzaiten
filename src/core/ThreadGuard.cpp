#include "core/ThreadGuard.h"

#include <QThread>
#include <QtGlobal>
#include <atomic>

namespace {
std::atomic<QThread *> guiThread{nullptr};
}

void ThreadGuard::markGuiThread()
{
    guiThread.store(QThread::currentThread(), std::memory_order_release);
}

bool ThreadGuard::onGuiThread()
{
    return guiThread.load(std::memory_order_acquire) == QThread::currentThread();
}

void ThreadGuard::assertNotGui(const char *operation)
{
    Q_ASSERT_X(!onGuiThread(), operation, "Runtime work must run outside the GUI thread");
    Q_UNUSED(operation);
}
