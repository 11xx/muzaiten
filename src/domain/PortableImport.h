#pragma once

#include "domain/PortableStage.h"

namespace muzaiten::domain {

namespace detail {
struct OwnCheckpoint {
    std::string_view listener, predecessor;
};
void recoverLegacyPortableExtensions(const Database &db, const PortableStop &stop);
std::optional<PortableImportOutcome> portableReceipt(const Database &core, const PortableStage &stage);
bool portableHasHistory(const PortableStage &stage);
PortableImportOutcome admitPortable(const Database &core, const PortableStage &stage,
    std::string_view historyOrigin, std::uint64_t historyFrontier, bool attached,
    CatalogueCommit &catalogue, const PortableStop &stop, const OwnCheckpoint *restore = nullptr);
}
}
