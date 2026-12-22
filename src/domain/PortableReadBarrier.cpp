#include "domain/PortableReadBarrier.h"

#include "core/QtEventLoopBridge.h"

#include <QSet>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace muzaiten::domain {
namespace {
std::mutex registry;
std::condition_variable available;
QSet<QString> importing;
QSet<PortableReadLane *> lanes;

struct LaneRef {
    PortableReadLane *lane = nullptr;
    muzaiten::native::AliveToken alive;
};

struct ThreadGate {
    QString file;
    std::thread::id thread;
    std::shared_ptr<std::promise<void>> ack;
    std::shared_future<void> resumed;
    std::size_t pending = 0;
    bool executed = false;
};
} // namespace

struct PortableReadGate {
    static void completeOnThread(const std::shared_ptr<ThreadGate> &gate,
                                 std::vector<LaneRef> liveLanes)
    {
        const bool hadLanes = !liveLanes.empty();
        try {
            for (const LaneRef &target : liveLanes) {
                if (target.alive.alive() && target.lane->closeIdle) {
                    target.lane->closeIdle();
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
        std::vector<LaneRef> liveLanes;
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
                if (candidate->file == gate->file && candidate->ownerThread == gate->thread) {
                    liveLanes.push_back(LaneRef{candidate, candidate->alive.token()});
                }
            }
            if (liveLanes.empty()) {
                gate->executed = true;
                gate->ack->set_value();
                return;
            }
            if (std::this_thread::get_id() == gate->thread) {
                gate->executed = true;
                shouldRunHere = true;
            } else {
                // A retiring lane was destroyed off-thread while sibling lanes still
                // live on gate->thread. Repost one slot onto a surviving lane.
                gate->pending = 1;
                postSlot(liveLanes.front().lane, gate);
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
        auto *loop = lane->ownerLoop;
        loop->post([slot]() {
            slot->settled = true;
            settleSlot(slot->gate);
        });
    }
};

PortableReadLane::PortableReadLane(QString path, std::function<void()> close,
                                   muzaiten::native::EventLoop *loop)
    : file(std::move(path))
    , closeIdle(std::move(close))
    , ownerThread(std::this_thread::get_id())
    , ownerLoop(loop != nullptr ? loop : &muzaiten::core::currentOrQtBridgedEventLoop())
{
    if (file.isEmpty()) return;
    std::unique_lock lock(registry);
    available.wait(lock, [this] { return !importing.contains(file); });
    lanes.insert(this);
}

PortableReadLane::~PortableReadLane()
{
    std::lock_guard lock(registry);
    alive.invalidate();
    lanes.remove(this);
}

PortableReadBarrier::PortableReadBarrier(QString path) : file(std::move(path))
{
    const auto resumed = resume.get_future().share();
    std::vector<std::future<void>> closed;
    std::vector<LaneRef> sameThreadLanes;
    const std::thread::id current = std::this_thread::get_id();
    {
        std::unique_lock lock(registry);
        available.wait(lock, [this] { return !importing.contains(file); });
        importing.insert(file);

        std::unordered_map<std::thread::id, std::vector<PortableReadLane *>> byThread;
        for (auto *lane : lanes) {
            if (lane->file != file) continue;
            if (lane->ownerThread == current) {
                sameThreadLanes.push_back(LaneRef{lane, lane->alive.token()});
            } else {
                byThread[lane->ownerThread].push_back(lane);
            }
        }
        // Group lanes by owning thread so multiple lanes on one thread drain
        // their idle handles before that thread parks once on resumed.wait().
        for (auto &[tid, threadLanes] : byThread) {
            auto gate = std::make_shared<ThreadGate>();
            gate->file = file;
            gate->thread = tid;
            gate->ack = std::make_shared<std::promise<void>>();
            gate->resumed = resumed;
            gate->pending = threadLanes.size();
            closed.push_back(gate->ack->get_future());
            for (auto *lane : threadLanes) {
                PortableReadGate::postSlot(lane, gate);
            }
        }
    }
    try {
        for (const LaneRef &target : sameThreadLanes) {
            if (target.alive.alive() && target.lane->closeIdle) {
                target.lane->closeIdle();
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
