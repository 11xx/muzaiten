#include "app/StartupStorage.h"

#include "app/AppPaths.h"
#include "app/LegacySource.h"
#include "app/StoreGeneration.h"
#include "core/StartupTiming.h"
#include "db/SqlUtil.h"
#include "features/FeatureStore.h"
#include "native/Json.h"
#include "native/SqliteDb.h"

#include <algorithm>
#include <filesystem>
#include <format>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

namespace StartupStorage {
namespace {

struct DirectoryStat {
    dev_t dev = 0;
    ino_t ino = 0;
    mode_t mode = 0;

    bool sameDirectory(const DirectoryStat &other) const
    {
        return dev == other.dev && ino == other.ino;
    }

    bool isOwnerOnly() const
    {
        constexpr mode_t unwanted = 0077 | S_ISUID | S_ISGID | S_ISVTX;
        return (mode & unwanted) == 0;
    }
};

std::optional<DirectoryStat> statDirectory(const std::string &path)
{
    if (path.empty()) {
        return std::nullopt;
    }
    struct stat info{};
    if (::stat(path.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) {
        return std::nullopt;
    }
    return DirectoryStat{info.st_dev, info.st_ino, info.st_mode};
}

struct StorageProbe {
    std::string name;
    std::string path;
    std::string versionTable;
    std::string versionKey;
    int version;
    std::optional<LegacySource::Store> owner;
    bool writable = true;
    std::string directoryError;
};

std::string inspectStore(const StorageProbe &store, const std::string &scratchParent, bool legacyStores,
    std::unique_ptr<FeatureStore> *openedFeatures = nullptr)
{
    if (!store.directoryError.empty()) {
        if (openedFeatures != nullptr) *openedFeatures = FeatureStore::closed();
        return store.directoryError;
    }
    std::error_code ec;
    const std::filesystem::path filePath = std::filesystem::absolute(std::filesystem::path(store.path), ec).lexically_normal();
    std::filesystem::path parentPath = filePath.parent_path();
    while (!parentPath.empty() && !std::filesystem::exists(parentPath, ec) && parentPath != parentPath.parent_path()) {
        parentPath = parentPath.parent_path();
    }
    struct stat parentSt{};
    const bool parentOk = ::stat(parentPath.c_str(), &parentSt) == 0 && S_ISDIR(parentSt.st_mode)
        && ::access(parentPath.c_str(), X_OK) == 0 && (!store.writable || ::access(parentPath.c_str(), W_OK) == 0);
    if (!parentOk) {
        if (openedFeatures != nullptr) *openedFeatures = FeatureStore::closed();
        return "The storage directory is unavailable or not writable";
    }
    struct stat linkSt{};
    const bool hasLstat = (::lstat(filePath.c_str(), &linkSt) == 0);
    struct stat targetSt{};
    const bool exists = (::stat(filePath.c_str(), &targetSt) == 0);
    if (!exists && !(hasLstat && S_ISLNK(linkSt.st_mode))) {
        if (openedFeatures != nullptr) *openedFeatures = FeatureStore::closed();
        if (store.owner) {
            for (const auto *suffix : {"-wal", "-shm", "-journal"}) {
                const std::string comp = store.path + suffix;
                struct stat compSt{};
                if (::stat(comp.c_str(), &compSt) == 0 || (::lstat(comp.c_str(), &compSt) == 0 && S_ISLNK(compSt.st_mode)))
                    return "A SQLite companion exists without its main database";
            }
        }
        return {};
    }
    if (!exists || !S_ISREG(targetSt.st_mode) || ::access(filePath.c_str(), R_OK) != 0
        || (store.writable && ::access(filePath.c_str(), W_OK) != 0)) {
        if (openedFeatures != nullptr) *openedFeatures = FeatureStore::closed();
        return "The database is not a readable, writable regular file";
    }
    if (store.owner) {
        try {
            LegacySource::inspectForStartup(*store.owner, store.path, scratchParent, legacyStores);
        } catch (const Failure &failure) {
            return failure.report.issues.front().error;
        }
        return {};
    }
    if (openedFeatures != nullptr && store.name == "features") {
        std::string error;
        *openedFeatures = FeatureStore::openInspected(store.path, &error);
        return error;
    }
    std::string error;
    muzaiten::native::SqliteOpenOptions opts;
    opts.readOnly = true;
    opts.createIfMissing = false;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 1000;
    auto opened = muzaiten::native::SqliteDb::open(std::filesystem::path(store.path), opts);
    if (!opened) {
        error = opened.error();
    } else {
        auto &db = *opened;
        std::unordered_set<std::string> tables;
        if (auto stmt = SqlUtil::prepare(db, "SELECT name FROM sqlite_master WHERE type = 'table';", &error)) {
            bool hadError = false;
            while (SqlUtil::stepChecked(*stmt, &hadError, &error)) {
                tables.insert(SqlUtil::columnString(*stmt, 0));
            }
        }
        if (error.empty()) {
            if (!store.versionTable.empty()) {
                (void)SqlUtil::validateSchemaVersion(db, store.versionTable,
                                                     store.versionKey, store.version, &error);
            }
            if (store.name == "artwork" && error.empty()) {
                if (auto uv = SqlUtil::prepare(db, "PRAGMA user_version;", &error)) {
                    bool hadError = false;
                    if (!SqlUtil::stepChecked(*uv, &hadError, &error)) {
                        if (error.empty()) error = "Could not read artwork cache schema version";
                    } else if (uv->columnInt(0) > 1) {
                        error = "Unsupported artwork cache schema version: " + std::to_string(uv->columnInt(0));
                    }
                }
            }
            const std::unordered_map<std::string, std::pair<std::string, std::string>> probes{
                {"artwork", {"artwork_blobs", "cache_key, data"}},
                {"features", {"files", "path, status"}},
            };
            const auto probeIt = probes.find(store.name);
            if (error.empty() && !tables.empty() && probeIt != probes.end()) {
                const auto &probe = probeIt->second;
                if (!tables.contains(probe.first)) {
                    error = "Unrecognized database schema";
                } else {
                    (void)SqlUtil::exec(db, "SELECT " + probe.second + " FROM " + probe.first + " LIMIT 0", &error);
                }
            }
        }
        db.close();
    }
    return error;
}

} // namespace

bool Report::ok() const
{
    return std::ranges::none_of(issues, [](const Issue &issue) { return issue.required; });
}

muzaiten::native::Json Report::json() const
{
    using muzaiten::native::Json;
    Json rows = Json::array();
    for (const auto &issue : issues) {
        rows.push_back(Json{
            {"store", issue.store},
            {"path", issue.path},
            {"error", issue.error},
            {"required", issue.required},
        });
    }
    return Json{
        {"schema", "muzaiten-storage-health/1"},
        {"phase", phase},
        {"ok", ok()},
        {"code", !ok() ? "storage_unavailable" : issues.empty() ? "ready" : "degraded"},
        {"issues", std::move(rows)},
    };
}

std::string Report::summary() const
{
    std::string out;
    for (std::size_t i = 0; i < issues.size(); ++i) {
        if (i > 0) out += "\n\n";
        const auto &issue = issues[i];
        out += std::format("{} ({}): {}\n{}", issue.store, issue.required ? "required" : "optional", issue.error, issue.path);
    }
    return out;
}

Failure::Failure(Report value)
    : std::runtime_error(value.summary()), report(std::move(value))
{
}

[[noreturn]] void fail(const std::string &store, const std::string &path, const std::string &error)
{
    std::error_code ec;
    std::string abs = path.empty() ? std::string{}
        : std::filesystem::absolute(std::filesystem::path(path), ec).lexically_normal().string();
    while (abs.size() > 1 && abs.back() == '/') abs.pop_back();
    throw Failure(Report{{Issue{store, abs, error, true}}, "initialize"});
}

Report inspect(const StoreGeneration &generation, bool legacyStores,
    std::unique_ptr<FeatureStore> *openedFeatures)
{
    using LegacySource::Store;
    std::string runtimeDataError;
    std::string profileDataError;
    std::string runtimeStateError;
    std::string profileCacheError;
    std::string profileConfigError;
    std::string runtimeConfigError;
    const std::string profileConfigPath = AppPaths::configDir(generation.profile(), true, &profileConfigError);
    std::string runtimeConfigPath;
    if (generation.legacyBridge() && generation.runtimeProfile().config != generation.profile().config) {
        runtimeConfigPath = AppPaths::configDir(generation.runtimeProfile(), true, &runtimeConfigError);
    }
    (void)AppPaths::dataDir(generation.runtimeProfile(), true, &runtimeDataError);
    if (generation.legacyBridge()) {
        (void)AppPaths::dataDir(generation.profile(), true, &profileDataError);
    } else {
        profileDataError = runtimeDataError;
    }
    (void)AppPaths::stateDir(generation.runtimeProfile(), true, &runtimeStateError);
    (void)AppPaths::cacheDir(generation.profile(), true, &profileCacheError);

    const std::vector<StorageProbe> stores{
        {"library", generation.library(false).path(), {}, {}, 0, Store::Library, true, runtimeDataError},
        {"playlists", generation.playlists(false).path(), {}, {}, 0, Store::Playlists, true, profileDataError},
        {"state", generation.settings(false).path(), {}, {}, 0, Store::State, true, runtimeStateError},
        {"history", generation.history(false).path(), {}, {}, 0, Store::History, true, profileDataError},
        {"artwork", generation.artwork(false), {}, {}, 0, std::nullopt, true, profileCacheError},
        {"features", generation.features(false), "meta", "schema_version",
            FeatureStore::maximumSchemaVersion, std::nullopt, false, profileDataError},
    };
    Report report;
    const std::string &cacheDir = generation.profile().cache;
    for (const auto &store : stores) {
        if (!legacyStores && (store.owner == Store::Playlists || store.owner == Store::History)) continue;
        const std::string error = inspectStore(store, cacheDir, legacyStores,
            store.name == "features" ? openedFeatures : nullptr);
        if (StartupTiming::recording() || StartupTiming::enabled) {
            const std::string phaseName = "preflight_" + store.name;
            StartupTiming::mark(phaseName.c_str(), error.empty());
        }
        if (!error.empty()) report.issues.push_back({store.name, store.path, error, store.owner.has_value()});
    }
    const auto profileConfigStat = statDirectory(profileConfigPath);
    const auto runtimeConfigStat = statDirectory(runtimeConfigPath);
    if (!profileConfigError.empty() && profileConfigStat && profileConfigStat->isOwnerOnly()) {
        profileConfigError.clear();
    }
    if (!runtimeConfigError.empty() && runtimeConfigStat && runtimeConfigStat->isOwnerOnly()) {
        runtimeConfigError.clear();
    }
    const bool samePhysicalConfig = profileConfigStat && runtimeConfigStat
        && profileConfigStat->sameDirectory(*runtimeConfigStat);
    if (!profileConfigError.empty()) {
        report.issues.push_back({"config", profileConfigPath, profileConfigError, false});
    }
    if (!runtimeConfigError.empty() && !(samePhysicalConfig && !profileConfigError.empty())) {
        report.issues.push_back({"config", runtimeConfigPath, runtimeConfigError, false});
    }
    return report;
}

} // namespace StartupStorage
