#pragma once

#include "projections/CatalogueSnapshot.h"
#include "runtime/LocalCatalogue.h"
#include "search/IndexCache.h"
#include "search/SearchSource.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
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

    // The published snapshot of any revision.
    static std::shared_ptr<const CatalogueSnapshot> latest(const std::string &cachePath);
    // Swaps the snapshot unless another one was published meanwhile.
    static void replaceCached(const std::string &cachePath, const std::shared_ptr<const CatalogueSnapshot> &expected,
                              std::shared_ptr<const CatalogueSnapshot> snapshot);
    // Held while one reader brings the snapshot up to date.
    static std::shared_ptr<std::mutex> refreshLock(const std::string &cachePath);
};

// The snapshot of the revision that `core` reads, for the default browse
// scope. When the published one is older, only the files changed since are read
// and the result stays in memory until persistCatalogue. Returns nothing when a
// full build is needed. `overlayBefore` is the version of the overlay from
// before `core` began its snapshot; the refreshed rows then replace it. Without
// it the overlay stays.
std::shared_ptr<const CatalogueSnapshot> currentCatalogue(const Database &profile,
                                                          const domain::CorePath &path,
                                                          domain::CoreStore &core,
                                                          const std::function<bool()> &cancelled = {},
                                                          OpenFailure *failureOut = nullptr,
                                                          std::optional<std::uint64_t> overlayBefore = {});

enum class PersistedCatalogue { Current, Written, NeedsBuild, Failed };

// Writes a patched snapshot to its file and publishes the mapped file in its
// place, which frees the rows held in memory.
PersistedCatalogue persistCatalogue(const std::string &cachePath);

// The turn to build the catalogue of one path from nothing. Whoever holds it is
// expected to publish the result, so the others wait for that instead of
// reading the whole library a second time.
class CatalogueBuildTurn final {
public:
    // Waits while another build runs. Returns nothing when cancelled. Never for
    // the runtime loop: a library list hands its turn on through that loop.
    static std::unique_ptr<CatalogueBuildTurn> wait(const std::string &cachePath, const std::function<bool()> &cancelled);
    // Returns nothing when another build runs.
    static std::unique_ptr<CatalogueBuildTurn> take(const std::string &cachePath);

    ~CatalogueBuildTurn();
    CatalogueBuildTurn(const CatalogueBuildTurn &) = delete;
    CatalogueBuildTurn &operator=(const CatalogueBuildTurn &) = delete;

private:
    struct State;
    explicit CatalogueBuildTurn(std::shared_ptr<State> state);
    static std::shared_ptr<State> stateFor(const std::string &cachePath);

    std::shared_ptr<State> m_state;
};

struct CatalogueCompileResult {
    bool ok = false;
    Search::CacheSignature signature;
    std::string stamp;
    std::shared_ptr<const CatalogueSnapshot> snapshot;
    // Populated only when mmap publication is disabled or unavailable.
    std::vector<Search::SearchRecord> fallbackRecords;
    // Somebody else built the snapshot, which can lack ratings made since.
    bool shared = false;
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

// The catalogue that a running build publishes, or one built here when there is
// none for the present revision.
CatalogueCompileResult sharedCatalogueProjection(
    const Database &profile,
    const domain::CorePath &path,
    const Search::SelectedSearchSource::Budgets &budgets,
    const std::function<bool()> &cancelled);

// Materializes a single BrowseAlbum (with its BrowseFile entries) directly from
// a mapped CatalogueSnapshot without building a full BrowseIndex map.
LocalCatalogue::BrowseAlbum browseAlbumFromSnapshot(const CatalogueSnapshot &snapshot,
                                                    std::uint32_t albumIndex);

} // namespace muzaiten::projections
