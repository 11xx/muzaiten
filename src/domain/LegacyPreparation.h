#pragma once

#include "app/AppPaths.h"
#include "domain/PortableStage.h"
#include "native/Json.h"

namespace muzaiten::domain {

class HistoryPath;
inline constexpr auto legacyAlbumRatingKind = "org.muzaiten.legacy-album-rating/1";
inline constexpr auto legacyPlaycountKind = "org.muzaiten.legacy-playcount-baseline/1";
inline constexpr auto legacyPlaylistMatchKind = "org.muzaiten.legacy-playlist-match/1";
inline constexpr auto legacyAdoptionName = ".legacy-adoption.json";
inline constexpr auto legacyRollbackName = ".legacy-rollback.cbor";
inline constexpr auto legacySuccessorName = ".legacy-successor.json";
inline constexpr auto legacySelectionStageName = "bridge-publication";

struct LegacyPreparation {
    std::filesystem::path workspace;
    std::string operation, sourceIdentity, sourceDigest, mediaRoot;
    AppPaths::Profile home;
};

struct LegacyPreparedRecords {
    std::unique_ptr<detail::PortableStage> stage;
    std::string listener, origin;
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
CoreResult<native::Json> readLegacyFacts(const HistoryPath &path, std::string_view after);

}
