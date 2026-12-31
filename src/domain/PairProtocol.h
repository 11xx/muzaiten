#pragma once

#include "domain/CoreSql.h"
#include "domain/DomainCommands.h"
#include "domain/PortableImport.h"

namespace muzaiten::domain::detail {

void recordStamp(const Database &db);
bool recordInvalidation(const Database &db, const CatalogueCommit &commit);
inline constexpr int maxWitnessBytes = 512;
void checkWitness(const Database &db, std::string_view origin);

struct WriteWitness {
    std::string origin;
    RowId serial;
    std::string token;
};

bool publishWitness(const Database &db, std::string_view origin, const std::optional<WriteWitness> &peer = {});

struct PairProtocol {
    using HistoryCall = std::function<void(std::function<void(HistoryStore &)>)>;

    struct CoreProgress {
        std::uint64_t coreFrontier = 0;
        std::uint64_t admitted = 0;
        std::uint64_t settled = 0;
        std::uint64_t quarantined = 0;
        std::optional<std::string> firstQuarantine;
    };

    struct HistoryProgress {
        std::uint64_t historyFrontier = 0;
        std::uint64_t applied = 0;
    };

    static const Database &sql(const CoreStore &);
    static const Database &sql(const HistoryStore &);
    static void publish(const CoreStore &);
    static void publish(const HistoryStore &, const std::optional<WriteWitness> &peer = {});
    static std::optional<WriteWitness> currentCoreWitness(const CoreStore &);
    static CoreProgress coreProgress(const CoreStore &core);
    static HistoryProgress historyProgress(const HistoryStore &history);

    static void start(CoreStore &core, const HistoryCall &history);
    static void recover(CoreStore &core, const HistoryCall &history, const std::function<bool()> &cancelled = {},
        bool restoring = false);
    // Whether a reader still keeps a store in rollback mode.
    static bool walPending(const CoreStore &core, const HistoryCall &history);
    static CrossStoreOutcome execute(CoreStore &core, const HistoryCall &history,
        const CrossStoreCommand &command, const std::function<bool()> &cancelled);
    static PortableImportOutcome importPortable(CoreStore &core, const HistoryCall &history,
        const PortableStage &stage, const PortableStop &stop, const OwnCheckpoint *restore = nullptr);
    static void restoreFresh(const HistoryPath &path, const PortableStage &stage, const OwnCheckpoint &choice,
        const PortableStop &stop, std::shared_ptr<GenerationLease> *heldLease = nullptr);
    static void verifyWritable(const HistoryPath &path, const PortableStop &stop);
    static void writeLegacyPair(const HistoryPath &path, const std::shared_ptr<GenerationLease> &owner,
        const std::function<void(const CoreInstallation &, const HistoryInstallation &)> &checkOwners,
        const std::function<CatalogueCommit(const Database &)> &change, const PortableStop &stop);
    static std::size_t enrichLegacyPlaylistMatches(const HistoryPath &path,
        const std::shared_ptr<GenerationLease> &owner,
        const std::function<void(const CoreInstallation &, const HistoryInstallation &)> &checkOwners,
        const std::function<std::size_t(const Database &)> &enrich, const PortableStop &stop);
    // Places the files an adopted older library lists. See CarryLegacyFiles.
    static void carryLegacyFiles(const HistoryPath &path, const std::vector<std::string> &enabledRoots,
        const PortableStop &stop);
    static void restoreUsed(const HistoryPath &path, const PortableStage &stage, const OwnCheckpoint &choice,
        const PortableStop &stop, const std::function<void()> &onStageCreated = {},
        std::shared_ptr<GenerationLease> *heldLease = nullptr);
    // Creates an empty settled pair with the genre rules that the player ships.
    static void createEmpty(const HistoryPath &path, const std::function<void()> &onStageCreated,
        std::shared_ptr<GenerationLease> *heldLease);
    static PairedCut cut(const CoreStore &core, const HistoryStore &history);
    static CoreResult<std::vector<std::string>> effects(const HistoryStore &history,
        std::uint64_t sequence, std::string_view after, unsigned limit);
    static CoreResult<std::optional<PairOperation>> operation(const CoreStore &core,
        const HistoryStore &history, std::uint64_t sequence);

private:
    static void initialize(const HistoryPath &path, const PortableStop &stop,
        const std::function<void()> &onStageCreated, std::shared_ptr<GenerationLease> *heldLease,
        const std::function<void(CoreStore &, const HistoryCall &)> &fill);
    static void flushWitnesses(CoreStore &core, const HistoryCall &history);
    static bool coreWitnessAdvanced(const CoreStore &core);
    static void clearCoreWitnessAdvanced(CoreStore &core);
};

}
