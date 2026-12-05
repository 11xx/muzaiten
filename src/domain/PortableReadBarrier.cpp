#include "domain/PortableReadBarrier.h"

#include <QSet>
#include <condition_variable>
#include <mutex>
#include <vector>

namespace muzaiten::domain {
namespace {
std::mutex registry;
std::condition_variable available;
QSet<QString> importing;
QSet<PortableReadLane *> lanes;
}

PortableReadLane::PortableReadLane(QString path, std::function<void()> close)
    : file(std::move(path)), closeIdle(std::move(close))
{
    if (file.isEmpty()) return;
    std::unique_lock lock(registry);
    available.wait(lock, [this] { return !importing.contains(file); });
    lanes.insert(this);
}

PortableReadLane::~PortableReadLane()
{
    std::lock_guard lock(registry);
    lanes.remove(this);
}

PortableReadBarrier::PortableReadBarrier(QString path) : file(std::move(path))
{
    const auto resumed = resume.get_future().share();
    std::vector<std::future<void>> closed;
    {
        std::unique_lock lock(registry);
        available.wait(lock, [this] { return !importing.contains(file); });
        importing.insert(file);
        for (auto *lane : lanes) {
            if (lane->file != file) continue;
            auto ack = std::make_shared<std::promise<void>>();
            closed.push_back(ack->get_future());
            QMetaObject::invokeMethod(lane, [lane, ack, resumed] {
                lane->closeIdle();
                ack->set_value();
                resumed.wait();
            }, Qt::QueuedConnection);
        }
    }
    // Destruction of a retiring lane also releases its queued acknowledgement.
    for (auto &ack : closed) ack.wait();
}

PortableReadBarrier::~PortableReadBarrier()
{
    std::lock_guard lock(registry);
    resume.set_value();
    importing.remove(file);
    available.notify_all();
}
}
