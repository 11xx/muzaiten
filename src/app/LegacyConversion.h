#pragma once

#include "app/LegacySource.h"
#include "app/StoreFile.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/LegacyPreparation.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::domain::detail { class Database; class Query; }

namespace LegacySource {

inline constexpr std::string_view legacyAdoptionIdentityRule = muzaiten::domain::legacyAdoptionIdentityRule;
inline constexpr std::size_t legacyIdentityReconcileBatchSize = 512;

struct LegacyIdentityReconciliationCounts {
    std::int64_t checked = 0;
    std::int64_t matched = 0;
    std::int64_t alreadyLinked = 0;
    std::int64_t linked = 0;
    std::int64_t skipped = 0;
};

struct LegacyIdentityReconciliationPlan {
    std::uint64_t frontier = 0;
    std::int64_t at = 0;
    std::vector<std::string> enabledRoots;
    LegacyIdentityReconciliationCounts counts;
    std::vector<muzaiten::domain::LegacyIdentityLinkProof> links;
};

muzaiten::domain::LegacyPreparedRecords convert(const Capture &source,
    const muzaiten::domain::LegacyPreparation &request, const CaptureOptions &options);
void visitPlaylistMatches(const Capture &source, const muzaiten::domain::LegacyPreparation &request,
    const CaptureOptions &options, std::string_view origin, std::string_view sourceGeneration,
    const muzaiten::domain::LegacyMatchVisitor &visit);
void verifyMedia(const muzaiten::domain::LegacyPreparation &request, const std::string &digest,
    const CaptureOptions &options);
void copyLibraryScope(const Capture &source, const std::string &runtimeLibrary, bool ordinaryInstallation,
    const CaptureOptions &options);
void copyInstallationSettings(const Capture &source, const std::string &runtimeState, const CaptureOptions &options);
// Keeps what an active pair reads from the old databases: playback witnesses
// and scrobbler sign-ins.
void retainPlaybackWitnesses(const Capture &source, const muzaiten::domain::LegacyPreparation &request,
    const AppPaths::Profile &runtime, const CaptureOptions &options);
void stageDeliveryContinuity(const Capture &source, const muzaiten::domain::LegacyPreparation &request,
    const std::string &runtimeLibrary, const StoreFile &delivery, const CaptureOptions &options);

muzaiten::domain::CoreResult<muzaiten::native::Json> previewLegacyRelink(const StoreGeneration &generation,
    bool includeDiffering, const std::function<bool()> &stopped);
muzaiten::domain::CoreResult<muzaiten::native::Json> confirmLegacyRelink(const StoreGeneration &generation,
    const std::string &digest, bool includeDiffering, const std::function<bool()> &stopped);
muzaiten::domain::CoreResult<LegacyIdentityReconciliationPlan> planLegacyIdentityReconciliation(
    const muzaiten::domain::CorePath &corePath,
    const std::optional<std::vector<std::string>> &enabledRoots,
    const std::function<bool()> &stopped);
muzaiten::domain::CoreResult<LegacyIdentityReconciliationCounts> reconcileLegacyIdentities(
    const StoreGeneration &generation, const std::function<bool()> &stopped);

class PlaybackWitnesses {
public:
    explicit PlaybackWitnesses(const muzaiten::domain::CorePath &path);
    ~PlaybackWitnesses();
    bool hasWitnesses();
    bool visitOriginal(const muzaiten::domain::CoreStore &core, std::string_view recording, std::string_view file,
        const std::optional<std::vector<std::string>> &roots,
        const std::function<void(const muzaiten::domain::LocalDirectoryFile &)> &visit,
        muzaiten::domain::FileCheck check = muzaiten::domain::FileCheck::Live);

private:
    void ensureOpened();
    const muzaiten::domain::CorePath &m_path;
    bool m_opened = false;
    bool m_hasAutomatic = false, m_hasReviewed = false;
    std::unique_ptr<muzaiten::domain::detail::Database> m_witnesses;
    std::unique_ptr<muzaiten::domain::detail::Query> m_automaticQuery;
    std::unique_ptr<muzaiten::domain::detail::Query> m_reviewedQuery;
};

} // namespace LegacySource
