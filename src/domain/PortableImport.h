#pragma once

#include "domain/PortableStage.h"

namespace muzaiten::domain {

namespace detail {
std::optional<PortableImportOutcome> portableReceipt(const Database &core, const PortableStage &stage);
bool portableHasHistory(const PortableStage &stage);
PortableImportOutcome admitPortable(const Database &core, const PortableStage &stage,
    std::string_view historyOrigin, std::uint64_t historyFrontier, bool attached,
    CatalogueCommit &catalogue, const PortableStop &stop);
}
}
