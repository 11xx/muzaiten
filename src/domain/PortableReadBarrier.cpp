#include "domain/PortableReadBarrier.h"

#include <QHash>
#include <QPointer>
#include <QSet>
#include <QThread>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <vector>

namespace muzaiten::domain {
namespace {
std::mutex registry;
std::condition_variable available;
QSet<QString> importing;
QSet<PortableReadLane *> lanes;

struct ThreadGate {
    QString file;
    QThread *thread = nullptr;
    std::shared_ptr<std::promise<void>> ack;
    std::shared_future<void> resumed;
    std::size_t pending = 0;
    bool executed = false;
};
} // namespace

struct PortableReadGate {
    static void completeOnThread(const std::shared_ptr<ThreadGate> &gate,
                                 std::vector<QPointer<PortableReadLane>> liveLanes)
    {
        const bool hadLanes = !liveLanes.empty();
        try {
            for (const QPointer<PortableReadLane> &target : liveLanes) {
                if (target && target->closeIdle) {
                    target->closeIdle();
                }
            }
        } catch (...) {
            gate->ack->set_value();
            if (hadLanes) {
                gate->resumed.wait();
            }
            throw;
        }
        gate->ack->set_value();
        if (hadLanes) {
            gate->resumed.wait();
        }
    }

    static void settleSlot(const std::shared_ptr<ThreadGate> &gate)
    {
        std::vector<QPointer<PortableReadLane>> liveLanes;
        bool shouldRunHere = false;
        {
            std::lock_guard lock(registry);
            if (gate->pending > 0) {
                --gate->pending;
            }
            if (gate->pending > 0 || gate->executed) {
                return;
            }
            for (auto *candidate : lanes) {
                if (candidate->file == gate->file && candidate->thread() == gate->thread) {
                    liveLanes.emplace_back(candidate);
                }
            }
            if (liveLanes.empty()) {
                gate->executed = true;
                gate->ack->set_value();
                return;
            }
            if (QThread::currentThread() == gate->thread) {
                gate->executed = true;
                shouldRunHere = true;
            } else {
                // A retiring lane was destroyed off-thread while sibling lanes still
                // live on gate->thread. Repost one slot onto a surviving lane.
                gate->pending = 1;
                postSlot(liveLanes.front().data(), gate);
                return;
            }
        }
        if (shouldRunHere) {
            completeOnThread(gate, std::move(liveLanes));
        }
    }

    struct Slot {
        std::shared_ptr<ThreadGate> gate;
        bool settled = false;

        explicit Slot(std::shared_ptr<ThreadGate> g) : gate(std::move(g)) {}
        ~Slot()
        {
            if (!settled && gate) {
                settleSlot(gate);
            }
        }
    };

    static void postSlot(PortableReadLane *lane, const std::shared_ptr<ThreadGate> &gate)
    {
        auto slot = std::make_shared<Slot>(gate);
        QMetaObject::invokeMethod(lane, [slot] {
            slot->settled = true;
            settleSlot(slot->gate);
        }, Qt::QueuedConnection);
    }
};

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
    std::vector<QPointer<PortableReadLane>> sameThreadLanes;
    QThread *current = QThread::currentThread();
    {
        std::unique_lock lock(registry);
        available.wait(lock, [this] { return !importing.contains(file); });
        importing.insert(file);

        QHash<QThread *, std::vector<PortableReadLane *>> byThread;
        for (auto *lane : lanes) {
            if (lane->file != file) continue;
            if (lane->thread() == current) {
                sameThreadLanes.emplace_back(lane);
            } else {
                byThread[lane->thread()].push_back(lane);
            }
        }
        // Group lanes by owning thread so multiple lanes on one thread drain
        // their idle handles before that thread parks once on resumed.wait().
        for (auto it = byThread.begin(); it != byThread.end(); ++it) {
            auto gate = std::make_shared<ThreadGate>();
            gate->file = file;
            gate->thread = it.key();
            gate->ack = std::make_shared<std::promise<void>>();
            gate->resumed = resumed;
            gate->pending = it.value().size();
            closed.push_back(gate->ack->get_future());
            for (auto *lane : it.value()) {
                PortableReadGate::postSlot(lane, gate);
            }
        }
    }
    try {
        for (const QPointer<PortableReadLane> &lane : sameThreadLanes) {
            if (lane && lane->closeIdle) {
                lane->closeIdle();
            }
        }
        // Destruction of a retiring lane also releases its queued acknowledgement.
        for (auto &ack : closed) ack.wait();
    } catch (...) {
        std::lock_guard lock(registry);
        resume.set_value();
        importing.remove(file);
        available.notify_all();
        throw;
    }
}

PortableReadBarrier::~PortableReadBarrier()
{
    std::lock_guard lock(registry);
    resume.set_value();
    importing.remove(file);
    available.notify_all();
}
}
