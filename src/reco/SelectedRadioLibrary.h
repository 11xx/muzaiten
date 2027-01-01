#pragma once

#include "db/Database.h"
#include "domain/DomainCommands.h"
#include "features/FeatureStore.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::projections {
class CatalogueDelta;
class CatalogueSnapshot;
} // namespace muzaiten::projections

namespace SelectedRadioLibrary {
using muzaiten::domain::CorePath;
using muzaiten::domain::CoreStore;
using muzaiten::domain::RadioAnnotation;

struct File {
    Track track;
    std::vector<std::string> foldedGenres, media;
    bool neverRadio = false;
    bool noLearn = false;
    bool canonicalNeverRadio = false;
    bool canonicalNoLearn = false;
    bool contentPin = false;
};

using Files = std::map<std::string, File>;

struct SnapshotHandle {
    std::shared_ptr<const muzaiten::projections::CatalogueSnapshot> snapshot;
    std::shared_ptr<muzaiten::projections::CatalogueDelta> delta;
    bool hasBridged = false;
};

// Opens (and when allowCompile is true, compiles on cache miss) the shared mmap
// CatalogueSnapshot for corePath. When allowCompile is false, performs only a
// lock-free cache check with zero SQLite catalogue scans (safe for runtime
// point lookups).
// ratingsReadAt is the version of the shared rating overlay before `core` was
// opened. Without it, or once the overlay has changed since, the ratings of
// `core` can be older than the shared ones and stay with the returned handle.
// A caller with `cancelled` waits for a build that runs already. Without it, as
// on the runtime loop, the call never waits for another one.
muzaiten::domain::CoreResult<SnapshotHandle> openSnapshot(
    CoreStore &core, const Database &config, const CorePath &corePath, bool allowCompile = true,
    std::optional<std::uint64_t> ratingsReadAt = std::nullopt, const std::function<bool()> &cancelled = {});

muzaiten::domain::CoreResult<Files> read(const CoreStore &core, const Database &config,
    const CorePath *corePath = nullptr, const std::function<bool()> &cancelled = {});
muzaiten::domain::CoreResult<std::optional<File>> readFile(const CoreStore &core, const Database &config,
    const std::string &path);
std::unique_ptr<FeatureStore> analysis(const FeatureStore &store, const Files &files);
std::unique_ptr<FeatureStore> analysis(const FeatureStore &store,
    const muzaiten::projections::CatalogueSnapshot &snapshot);
muzaiten::domain::CoreResult<std::string> observedRecording(const CoreStore &core, const Track &track,
    const std::optional<std::vector<std::string>> &roots);
muzaiten::domain::CoreResult<bool> readFlag(const CoreStore &core,
    const muzaiten::domain::CoreInstallation &installation,
    std::string_view subject, RadioAnnotation key);
bool flag(const CoreStore &core, const muzaiten::domain::CoreInstallation &installation,
    std::string_view subject, RadioAnnotation key);
bool flag(const CoreStore &core, const Track &track, RadioAnnotation key);
RadioCandidateRow candidateRow(const File &file);
RadioCandidateRow candidateRow(const muzaiten::projections::CatalogueSnapshot &snapshot,
    std::uint32_t index, const muzaiten::projections::CatalogueDelta *delta = nullptr);
} // namespace SelectedRadioLibrary
