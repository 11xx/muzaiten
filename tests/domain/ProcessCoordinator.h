#pragma once

#include "domain/DomainCoordinator.h"

#include <QEventLoop>
#include <memory>
#include <utility>

namespace muzaiten::test {

// Standalone callers must keep Qt running until all three lanes have closed,
// including when a refused operation unwinds the caller.
struct CloseProcessCoordinator {
    void operator()(domain::DomainCoordinator *owner) const
    {
        QEventLoop loop;
        owner->close([&loop] { loop.quit(); });
        loop.exec(QEventLoop::ExcludeUserInputEvents);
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
