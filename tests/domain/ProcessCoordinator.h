#pragma once

#include "domain/DomainCoordinator.h"
#include "native/EventLoop.h"

#include <memory>
#include <utility>

namespace muzaiten::test {

// Standalone callers must keep the event loop running until all three lanes have closed,
// including when a refused operation unwinds the caller.
struct CloseProcessCoordinator {
    void operator()(domain::DomainCoordinator *owner) const
    {
        auto &nativeLoop = muzaiten::native::EventLoop::requireCurrent();
        bool closed = false;
        owner->close([&closed] { closed = true; });
        while (!closed) {
            nativeLoop.runOnce(50);
        }
        delete owner;
    }
};

using ProcessCoordinator = std::unique_ptr<domain::DomainCoordinator, CloseProcessCoordinator>;

inline ProcessCoordinator makeProcessCoordinator(const domain::HistoryPath &path, domain::DomainOpen mode,
                                                 domain::DomainCoordinator::Ready ready)
{
    return ProcessCoordinator{new domain::DomainCoordinator(path, mode, std::move(ready))};
}

}
