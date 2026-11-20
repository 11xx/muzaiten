#pragma once

#include "domain/CoreSql.h"
#include "domain/DomainCommands.h"

namespace muzaiten::domain::detail {

void recordStamp(const Database &db);
bool recordInvalidation(const Database &db, const CatalogueCommit &commit);
void checkWitness(const Database &db, std::string_view origin, bool advance);

struct PairProtocol {
    using HistoryCall = std::function<void(std::function<void(HistoryStore &)>)>;

    static const Database &sql(const CoreStore &);
    static const Database &sql(const HistoryStore &);
    static void witness(const CoreStore &, bool advance);
    static void witness(const HistoryStore &, bool advance);
    static void publish(const auto &store) { witness(store, true); }

    static void start(CoreStore &core, const HistoryCall &history);
    static void recover(CoreStore &core, const HistoryCall &history, const std::function<bool()> &cancelled = {});
    static CrossStoreOutcome execute(CoreStore &core, const HistoryCall &history,
        const CrossStoreCommand &command, const std::function<bool()> &cancelled);
    static PairedCut cut(const CoreStore &core, const HistoryStore &history);
    static CoreResult<std::vector<std::string>> effects(const HistoryStore &history,
        std::uint64_t sequence, std::string_view after, unsigned limit);
    static CoreResult<std::optional<PairOperation>> operation(const CoreStore &core,
        const HistoryStore &history, std::uint64_t sequence);
};

}
