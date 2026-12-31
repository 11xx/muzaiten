#pragma once

#include "projections/CatalogueSnapshot.h"
#include "runtime/LocalCatalogue.h"
#include "search/IndexCache.h"
#include "search/SearchSource.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class Database;

namespace muzaiten::domain {
class CorePath;
class CoreStore;
} // namespace muzaiten::domain

namespace muzaiten::projections {

// Resolves <cacheDir>/projections/catalogue-<gen>.idx for a CorePath.
std::string catalogueProjectionPath(const domain::CorePath &path);

// Builds the deterministic freshness stamp matching a Search::CacheSignature.
std::string catalogueStampFromSignature(const Search::CacheSignature &signature);

// Builds the deterministic freshness stamp directly from CoreStore + profile roots.
std::string buildCatalogueStamp(const Database &profile,
                                const domain::CorePath &path,
                                const domain::CoreStore &core,
                                Search::CacheSignature *signatureOut = nullptr,
                                std::optional<std::vector<std::string>> *rootsOut = nullptr,
                                std::string *mpdRevisionOut = nullptr);

// Process-wide shared cache of open CatalogueSnapshot instances + live
// CatalogueDelta overlays keyed by catalogue projection path.
class CatalogueRegistry final {
public:
    static std::shared_ptr<const CatalogueSnapshot> openCached(const std::string &cachePath,
                                                               std::string_view expectedStamp,
                                                               OpenOptions options = {},
                                                               OpenFailure *failureOut = nullptr);
    static void publishCached(const std::string &cachePath,
                              std::shared_ptr<const CatalogueSnapshot> snapshot,
                              std::optional<std::uint64_t> clearDeltaIfVersion = std::nullopt,
                              bool clearDelta = true);
    static void invalidate(const std::string &cachePath);
    static std::shared_ptr<CatalogueDelta> deltaFor(const std::string &cachePath);
};

struct CatalogueCompileResult {
    bool ok = false;
    Search::CacheSignature signature;
    std::string stamp;
    std::shared_ptr<const CatalogueSnapshot> snapshot;
    // Populated only when mmap publication is disabled or unavailable.
    std::vector<Search::SearchRecord> fallbackRecords;
};

CatalogueCompileResult compileCatalogueProjection(
    const Database &profile,
    const domain::CorePath &path,
    const Search::SelectedSearchSource::Budgets &budgets = {},
    const std::function<bool()> &cancelled = {},
    bool writeProjectionFile = true);

CatalogueCompileResult compileCatalogueProjection(
    const Database &profile,
    const domain::CorePath &path,
    domain::CoreStore &core,
    const Search::SelectedSearchSource::Budgets &budgets = {},
    const std::function<bool()> &cancelled = {},
    bool writeProjectionFile = true,
    const LocalCatalogue::BrowseIndex *preparedBrowse = nullptr,
    std::optional<std::string_view> preparedExcludedKey = std::nullopt,
    // The overlay version before `core` was opened. Edits made since stay.
    std::optional<std::uint64_t> ratingsReadAt = std::nullopt);

// Materializes a single BrowseAlbum (with its BrowseFile entries) directly from
// a mapped CatalogueSnapshot without building a full BrowseIndex map.
LocalCatalogue::BrowseAlbum browseAlbumFromSnapshot(const CatalogueSnapshot &snapshot,
                                                    std::uint32_t albumIndex);

} // namespace muzaiten::projections
