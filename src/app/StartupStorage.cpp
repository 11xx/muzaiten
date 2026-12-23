#include "app/StartupStorage.h"
#include "core/StartupTiming.h"

#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "app/LegacySource.h"
#include "runtime/JsonQt.h"
#include "db/SqlUtil.h"
#include "features/FeatureStore.h"
#include "native/SqliteDb.h"

#include <QMap>
#include <QSet>

#include <algorithm>
#include <filesystem>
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

std::optional<DirectoryStat> statDirectory(const QString &path)
{
    if (path.isEmpty()) {
        return std::nullopt;
    }
    struct stat info{};
    const std::string encoded = path.toStdString();
    if (::stat(encoded.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) {
        return std::nullopt;
    }
    return DirectoryStat{info.st_dev, info.st_ino, info.st_mode};
}

struct StorageProbe {
    QString name;
    QString path;
    QString versionTable;
    QString versionKey;
    int version;
    std::optional<LegacySource::Store> owner;
    bool writable = true;
    QString directoryError;
};

QString inspectStore(const StorageProbe &store, const QString &scratchParent, bool legacyStores,
    std::unique_ptr<FeatureStore> *openedFeatures = nullptr)
{
    if (!store.directoryError.isEmpty()) {
        if (openedFeatures != nullptr) *openedFeatures = FeatureStore::closed();
        return store.directoryError;
    }
    std::error_code ec;
    const std::filesystem::path filePath = std::filesystem::absolute(std::filesystem::path(store.path.toStdString()), ec).lexically_normal();
    std::filesystem::path parentPath = filePath.parent_path();
    while (!parentPath.empty() && !std::filesystem::exists(parentPath, ec) && parentPath != parentPath.parent_path()) {
        parentPath = parentPath.parent_path();
    }
    struct stat parentSt{};
    const bool parentOk = ::stat(parentPath.c_str(), &parentSt) == 0 && S_ISDIR(parentSt.st_mode)
        && ::access(parentPath.c_str(), X_OK) == 0 && (!store.writable || ::access(parentPath.c_str(), W_OK) == 0);
    if (!parentOk) {
        if (openedFeatures != nullptr) *openedFeatures = FeatureStore::closed();
        return QStringLiteral("The storage directory is unavailable or not writable");
    }
    struct stat linkSt{};
    const bool hasLstat = (::lstat(filePath.c_str(), &linkSt) == 0);
    struct stat targetSt{};
    const bool exists = (::stat(filePath.c_str(), &targetSt) == 0);
    if (!exists && !(hasLstat && S_ISLNK(linkSt.st_mode))) {
        if (openedFeatures != nullptr) *openedFeatures = FeatureStore::closed();
        if (store.owner) {
            for (const auto *suffix : {"-wal", "-shm", "-journal"}) {
                const std::string comp = store.path.toStdString() + suffix;
                struct stat compSt{};
                if (::stat(comp.c_str(), &compSt) == 0 || (::lstat(comp.c_str(), &compSt) == 0 && S_ISLNK(compSt.st_mode)))
                    return QStringLiteral("A SQLite companion exists without its main database");
            }
        }
        return {};
    }
    if (!exists || !S_ISREG(targetSt.st_mode) || ::access(filePath.c_str(), R_OK) != 0
        || (store.writable && ::access(filePath.c_str(), W_OK) != 0)) {
        if (openedFeatures != nullptr) *openedFeatures = FeatureStore::closed();
        return QStringLiteral("The database is not a readable, writable regular file");
    }
    if (store.owner) {
        try {
            LegacySource::inspectForStartup(*store.owner, store.path, scratchParent, legacyStores);
        } catch (const Failure &failure) {
            return failure.report.issues.first().error;
        }
        return {};
    }
    if (openedFeatures != nullptr && store.name == QStringLiteral("features")) {
        std::string error;
        *openedFeatures = FeatureStore::openInspected(store.path.toStdString(), &error);
        return QString::fromStdString(error);
    }
    std::string error;
    muzaiten::native::SqliteOpenOptions opts;
    opts.readOnly = true;
    opts.createIfMissing = false;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 1000;
    auto opened = muzaiten::native::SqliteDb::open(std::filesystem::path(store.path.toStdString()), opts);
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
            if (!store.versionTable.isEmpty()) {
                (void)SqlUtil::validateSchemaVersion(db, store.versionTable.toStdString(),
                                                     store.versionKey.toStdString(), store.version, &error);
            }
            if (store.name == QStringLiteral("artwork") && error.empty()) {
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
            const auto probeIt = probes.find(store.name.toStdString());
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
    return QString::fromStdString(error);
}

} // namespace

bool Report::ok() const
{
    return std::ranges::none_of(issues, [](const Issue &issue) { return issue.required; });
}

muzaiten::native::Json Report::json() const
{
    using muzaiten::native::Json;
    namespace jsonqt = muzaiten::jsonqt;
    Json rows = Json::array();
    for (const auto &issue : issues) {
        rows.push_back(Json{
            {"store", jsonqt::jstr(issue.store)},
            {"path", jsonqt::jstr(issue.path)},
            {"error", jsonqt::jstr(issue.error)},
            {"required", issue.required},
        });
    }
    return Json{
        {"schema", "muzaiten-storage-health/1"},
        {"phase", jsonqt::jstr(phase)},
        {"ok", ok()},
        {"code", !ok() ? "storage_unavailable" : issues.isEmpty() ? "ready" : "degraded"},
        {"issues", std::move(rows)},
    };
}

QString Report::summary() const
{
    QStringList lines;
    for (const auto &issue : issues) {
        lines.append(QStringLiteral("%1 (%2): %3\n%4")
            .arg(issue.store, issue.required ? QStringLiteral("required") : QStringLiteral("optional"), issue.error, issue.path));
    }
    return lines.join(QStringLiteral("\n\n"));
}

Failure::Failure(Report value)
    : std::runtime_error(value.summary().toStdString()), report(std::move(value))
{
}

[[noreturn]] void fail(const QString &store, const QString &path, const QString &error)
{
    std::error_code ec;
    std::string abs = path.isEmpty() ? std::string{}
        : std::filesystem::absolute(std::filesystem::path(path.toStdString()), ec).lexically_normal().string();
    while (abs.size() > 1 && abs.back() == '/') abs.pop_back();
    throw Failure(Report{{Issue{store, QString::fromStdString(abs), error, true}}, QStringLiteral("initialize")});
}

Report inspect(const StoreGeneration &generation, bool legacyStores,
    std::unique_ptr<FeatureStore> *openedFeatures)
{
    using LegacySource::Store;
    std::string runtimeDataErrorStd;
    std::string profileDataErrorStd;
    std::string runtimeStateErrorStd;
    std::string profileCacheErrorStd;
    std::string profileConfigErrorStd;
    std::string runtimeConfigErrorStd;
    const QString profileConfigPath = QString::fromStdString(
        AppPaths::configDir(generation.profile(), true, &profileConfigErrorStd));
    QString runtimeConfigPath;
    if (generation.legacyBridge() && generation.runtimeProfile().config != generation.profile().config) {
        runtimeConfigPath = QString::fromStdString(
            AppPaths::configDir(generation.runtimeProfile(), true, &runtimeConfigErrorStd));
    }
    (void)AppPaths::dataDir(generation.runtimeProfile(), true, &runtimeDataErrorStd);
    if (generation.legacyBridge()) {
        (void)AppPaths::dataDir(generation.profile(), true, &profileDataErrorStd);
    } else {
        profileDataErrorStd = runtimeDataErrorStd;
    }
    (void)AppPaths::stateDir(generation.runtimeProfile(), true, &runtimeStateErrorStd);
    (void)AppPaths::cacheDir(generation.profile(), true, &profileCacheErrorStd);

    const QString runtimeDataError = QString::fromStdString(runtimeDataErrorStd);
    const QString profileDataError = QString::fromStdString(profileDataErrorStd);
    const QString runtimeStateError = QString::fromStdString(runtimeStateErrorStd);
    const QString profileCacheError = QString::fromStdString(profileCacheErrorStd);
    QString profileConfigError = QString::fromStdString(profileConfigErrorStd);
    QString runtimeConfigError = QString::fromStdString(runtimeConfigErrorStd);

    const QVector<StorageProbe> stores{
        {QStringLiteral("library"), QString::fromStdString(generation.library(false).path()), {}, {}, 0, Store::Library, true, runtimeDataError},
        {QStringLiteral("playlists"), QString::fromStdString(generation.playlists(false).path()), {}, {}, 0, Store::Playlists, true, profileDataError},
        {QStringLiteral("state"), QString::fromStdString(generation.settings(false).path()), {}, {}, 0, Store::State, true, runtimeStateError},
        {QStringLiteral("history"), QString::fromStdString(generation.history(false).path()), {}, {}, 0, Store::History, true, profileDataError},
        {QStringLiteral("artwork"), QString::fromStdString(generation.artwork(false)), {}, {}, 0, std::nullopt, true, profileCacheError},
        {QStringLiteral("features"), QString::fromStdString(generation.features(false)), QStringLiteral("meta"), QStringLiteral("schema_version"),
            FeatureStore::maximumSchemaVersion, std::nullopt, false, profileDataError},
    };
    Report report;
    const QString cacheDir = QString::fromStdString(generation.profile().cache);
    for (const auto &store : stores) {
        if (!legacyStores && (store.owner == Store::Playlists || store.owner == Store::History)) continue;
        const QString error = inspectStore(store, cacheDir, legacyStores,
            store.name == QStringLiteral("features") ? openedFeatures : nullptr);
        if (StartupTiming::recording() || StartupTiming::enabled) StartupTiming::mark(
            (QByteArrayLiteral("preflight_") + store.name.toLatin1()).constData(), error.isEmpty());
        if (!error.isEmpty()) report.issues.append({store.name, store.path, error, store.owner.has_value()});
    }
    const auto profileConfigStat = statDirectory(profileConfigPath);
    const auto runtimeConfigStat = statDirectory(runtimeConfigPath);
    if (!profileConfigError.isEmpty() && profileConfigStat && profileConfigStat->isOwnerOnly()) {
        profileConfigError.clear();
    }
    if (!runtimeConfigError.isEmpty() && runtimeConfigStat && runtimeConfigStat->isOwnerOnly()) {
        runtimeConfigError.clear();
    }
    const bool samePhysicalConfig = profileConfigStat && runtimeConfigStat
        && profileConfigStat->sameDirectory(*runtimeConfigStat);
    if (!profileConfigError.isEmpty()) {
        report.issues.append({QStringLiteral("config"), profileConfigPath, profileConfigError, false});
    }
    if (!runtimeConfigError.isEmpty() && !(samePhysicalConfig && !profileConfigError.isEmpty())) {
        report.issues.append({QStringLiteral("config"), runtimeConfigPath, runtimeConfigError, false});
    }
    return report;
}

} // namespace StartupStorage
