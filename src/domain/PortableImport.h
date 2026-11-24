#pragma once

#include "domain/PortableStage.h"

namespace muzaiten::domain {

namespace detail {
void recoverLegacyPortableExtensions(const Database &db, const PortableStop &stop);
std::optional<PortableImportOutcome> portableReceipt(const Database &core, const PortableStage &stage);
bool portableHasHistory(const PortableStage &stage);
PortableImportOutcome admitPortable(const Database &core, const PortableStage &stage,
    std::string_view historyOrigin, std::uint64_t historyFrontier, bool attached,
    CatalogueCommit &catalogue, const PortableStop &stop);
}
}
