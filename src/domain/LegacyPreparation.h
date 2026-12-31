#pragma once

#include "app/AppPaths.h"
#include "domain/LegacyConstants.h"
#include "domain/PortableStage.h"
#include "native/Json.h"

namespace muzaiten::domain {

class HistoryPath;

enum class LegacyStep { Write, Verify };
using LegacyProgress = std::function<void(LegacyStep step, std::uint64_t done, std::uint64_t total)>;

struct LegacyPreparation {
    std::filesystem::path workspace;
    std::string operation, sourceIdentity, sourceDigest, mediaRoot;
    AppPaths::Profile home;
    // An unattended upgrade works in the profile's own upgrade area and reads
    // rating tags below every enabled library folder that is present.
    bool unattended = false;
    LegacyProgress progress = {};
};

struct LegacyPreparedRecords {
    std::unique_ptr<detail::PortableStage> stage;
    std::string listener, origin;
    // Folders the older library plays from.
    std::vector<std::string> enabledRoots;
    native::Json preview = native::Json::object();
};

using PrepareLegacyRecords = std::function<LegacyPreparedRecords()>;
using LegacyPairFence = std::function<void(const HistoryPath &, const std::function<void(const std::string &)> &)>;
using LegacyRecheck = std::function<void(const std::string &mediaDigest)>;
using PrepareLegacyRuntime = std::function<void(const AppPaths::Profile &)>;
using LegacyMatchVisitor = std::function<void(std::string_view playlist, std::int64_t row,
    std::int64_t ordinal, const musicdata::Value &evidence)>;
using ReadLegacyPlaylistMatches = std::function<void(std::string_view origin, std::string_view generation,
    const LegacyMatchVisitor &visit)>;
enum class LegacyCutover { Confirm, Rollback, Resume, RecoverMatches };

CoreResult<native::Json> prepareLegacyPair(const LegacyPreparation &request,
    const PrepareLegacyRecords &records, const LegacyPairFence &fence, const detail::PortableStop &stop);
CoreResult<native::Json> selectLegacyPair(const LegacyPreparation &request, LegacyCutover action,
    const std::string &preparationDigest, const std::filesystem::path &publicationScratch,
    const LegacyPairFence &fence, const LegacyRecheck &recheck,
    const PrepareLegacyRuntime &initializeRuntime, const PrepareLegacyRuntime &retainPlayback,
    const ReadLegacyPlaylistMatches &playlistMatches, const detail::PortableStop &stop);
// Takes an unattended switch back that never published its selection: the pair
// moves into the workspace as discarded-<generation> and the receipt goes.
// Proves under the locks of the switch that the receipt is this operation's
// own and the pair as it was prepared. Fails with RecoveryRequired and leaves
// everything in place otherwise.
CoreResult<void> withdrawLegacyPair(const LegacyPreparation &request, const std::string &generation,
    const LegacyPairFence &fence, const std::function<bool()> &runtimeUnused);
// Removes the unfinished stage of this operation under the locks of a switch.
// Its record has to name the operation and the directory's inode, and no
// selection or receipt its generation. Without that proof the stage stays, and
// a new preparation goes on beside it.
CoreResult<void> discardLegacyPreparation(const LegacyPreparation &request);
CoreResult<native::Json> readLegacyFacts(const HistoryPath &path, std::string_view after);

}
