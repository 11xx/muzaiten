#pragma once

#include "domain/DomainCoordinator.h"
#include "native/EventLoop.h"

#ifdef QT_CORE_LIB
#include <QEventLoop>
#endif
#include <memory>
#include <utility>

namespace muzaiten::test {

// Standalone callers must keep the event loop running until all three lanes have closed,
// including when a refused operation unwinds the caller.
struct CloseProcessCoordinator {
    void operator()(domain::DomainCoordinator *owner) const
    {
        if (auto *nativeLoop = muzaiten::native::EventLoop::current()) {
            bool closed = false;
            owner->close([&closed] { closed = true; });
            while (!closed) {
                nativeLoop->runOnce(50);
            }
        }
#ifdef QT_CORE_LIB
        else {
            QEventLoop loop;
            bool closed = false;
            owner->close([&closed, &loop] {
                closed = true;
                loop.quit();
            });
            if (!closed) {
                loop.exec(QEventLoop::ExcludeUserInputEvents);
            }
        }
#endif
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
