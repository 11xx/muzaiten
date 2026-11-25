#pragma once

#include "domain/CheckpointRestore.h"
#include "domain/PortableStage.h"

namespace muzaiten::domain {

namespace detail {
struct UsedPrior {
    const Database *core = nullptr;
    const Database *history = nullptr;
    std::string_view coreOrigin;
    std::string_view historyOrigin;
    ListenerReconciliation reconciliation = ListenerReconciliation::None;
    std::string_view reconciledListener;
};

struct OwnCheckpoint {
    std::string_view listener, predecessor;
    const UsedPrior *prior = nullptr;
};
void recoverLegacyPortableExtensions(const Database &db, const PortableStop &stop);
std::optional<PortableImportOutcome> portableReceipt(const Database &core, const PortableStage &stage);
bool portableReceiptNeedsRepair(const Database &core, const PortableStage &stage, const PortableStop &stop);
PortableImportOutcome repairPortableReceipt(const Database &core, const PortableStage &stage,
    const PortableImportOutcome &receipt, CatalogueCommit &catalogue, const PortableStop &stop);
bool portableHasHistory(const PortableStage &stage);
PortableImportOutcome admitPortable(const Database &core, const PortableStage &stage,
    std::string_view historyOrigin, std::uint64_t historyFrontier, bool attached,
    CatalogueCommit &catalogue, const PortableStop &stop, const OwnCheckpoint *restore = nullptr);
}
}
