#include "app/StoreGeneration.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <algorithm>
#include <expected>
#include <filesystem>

namespace {
namespace fs = std::filesystem;

constexpr auto libraryName = "library.sqlite";
constexpr auto playlistsName = "playlists.sqlite";
constexpr auto historyName = "history.sqlite";
constexpr auto settingsName = "state.sqlite";
constexpr auto featuresName = "features.sqlite";
constexpr auto artworkName = "artwork.sqlite";

QString child(const QString &dir, const char *name)
{
    return QDir(dir).filePath(QString::fromLatin1(name));
}

fs::path absolute(const QString &path)
{
    const fs::path native = QFile::encodeName(path).constData();
    if (native.is_absolute()) return native;
    return fs::path(QFile::encodeName(QDir::currentPath()).constData()) / native;
}

// Canonicalize every existing prefix. A missing suffix can be checked against
// the nearest existing ancestor, but even a dangling link must resolve.
fs::path resolvedPath(const QString &path)
{
    const auto input = absolute(path);
    auto resolved = input.root_path();
    for (const auto &part : input.relative_path()) {
        resolved /= part;
        std::error_code error;
        const auto status = fs::symlink_status(resolved, error);
        if (error == std::errc::no_such_file_or_directory) continue;
        if (!error && fs::is_symlink(status)) resolved = fs::canonical(resolved, error);
        if (error) {
            throw StoreGeneration::Refusal(path, QStringLiteral("Cannot verify an isolated store path"));
        }
    }
    resolved = resolved.lexically_normal();
    if (!resolved.has_filename() && resolved.has_relative_path()) resolved = resolved.parent_path();
    return resolved;
}

bool within(const fs::path &path, const fs::path &root)
{
    return std::ranges::starts_with(path, root);
}

void validateDarkProfile(const AppPaths::Profile &profile, const QStringList &explicitStorePaths)
{
    if (profile.root.isEmpty()) {
        throw StoreGeneration::Refusal({}, QStringLiteral("A non-legacy store generation requires an explicit isolated state root"));
    }
    const auto root = resolvedPath(profile.root);
    const auto xdg = AppPaths::xdgProfile();
    const auto ordinary = AppPaths::ordinaryProfile();
    for (const auto &path : {xdg.data, xdg.state, xdg.cache, xdg.config,
                             ordinary.data, ordinary.state, ordinary.cache}) {
        const auto target = resolvedPath(path);
        if (within(root, target) || within(target, root)) {
            throw StoreGeneration::Refusal(profile.root, QStringLiteral("The isolated state root overlaps the ordinary profile"));
        }
    }
    for (const auto &file : {child(ordinary.data, libraryName), child(ordinary.data, playlistsName),
                             child(ordinary.data, historyName), child(ordinary.state, settingsName)}) {
        if (within(resolvedPath(file), root)) {
            throw StoreGeneration::Refusal(profile.root, QStringLiteral("The isolated state root overlaps the ordinary profile"));
        }
    }
    const auto contained = [&root](const QString &path) {
        const auto target = resolvedPath(path);
        if (!within(target, root)) {
            throw StoreGeneration::Refusal(path, QStringLiteral("Store path escapes the isolated state root"));
        }
        return target;
    };
    const auto checkDatabaseFile = [&contained](const QString &path) {
        const auto target = contained(path);
        std::error_code error;
        const auto status = fs::status(target, error);
        if (error == std::errc::no_such_file_or_directory) return target;
        if (!error && fs::is_regular_file(status)) {
            const auto links = fs::hard_link_count(target, error);
            if (!error && links == 1) return target;
        }
        throw StoreGeneration::Refusal(path, QStringLiteral("Cannot verify an isolated store file"));
    };
    for (const auto &dir : {profile.root, profile.data, profile.state, profile.cache, profile.config}) {
        contained(dir);
        if (QFileInfo::exists(dir) && !QFileInfo(dir).isDir()) {
            throw StoreGeneration::Refusal(dir, QStringLiteral("The isolated store directory is not a directory"));
        }
    }
    const QStringList profileStores{child(profile.data, libraryName), child(profile.data, playlistsName),
                          child(profile.data, historyName), child(profile.data, featuresName),
                          child(profile.state, settingsName), child(profile.state, "extensions.sqlite"),
                          child(profile.cache, artworkName), child(profile.cache, "semantic-query.sqlite")};
    for (const auto &db : profileStores + explicitStorePaths) {
        if (db.isEmpty()) continue;
        const auto target = checkDatabaseFile(db);
        const QString canonical = QFile::decodeName(target.c_str());
        const bool aliased = absolute(db) != target;
        for (const auto *suffix : {"-wal", "-shm", "-journal", ".lock"}) {
            const QString extension = QString::fromLatin1(suffix);
            checkDatabaseFile(db + extension);
            if (aliased) checkDatabaseFile(canonical + extension);
        }
    }
    for (const auto &path : {child(profile.config, "muzaiten.conf"), child(profile.config, "radio-profiles.json"),
                             child(profile.config, "radio-taste-seeds.json"), child(profile.config, "radio-taste-seeds.json.lock"),
                             child(profile.data, "extensions-data"), child(profile.state, "extensions"),
                             child(child(profile.root, "data"), "extensions"),
                             child(profile.cache, "extensions"), child(profile.cache, "mpd-artwork"),
                             child(profile.cache, "search-index.cache"), child(profile.state, "muzaiten.lock")}) {
        contained(path);
    }
}
}

StoreGeneration::Refusal::Refusal(QString location, QString message)
    : std::runtime_error(message.toStdString()), path(std::move(location))
{
}

StoreGeneration StoreGeneration::select()
{
    return select({});
}

StoreGeneration StoreGeneration::select(const QStringList &explicitStorePaths)
{
    auto profile = AppPaths::resolveProfile();
    const auto request = qEnvironmentVariable("MUZAITEN_STORE_GENERATION").trimmed();
    if (!request.isEmpty() && request != QLatin1String("legacy")) {
        validateDarkProfile(profile, explicitStorePaths);
        throw Refusal(profile.root, QStringLiteral("Store generation '%1' is unavailable in this build").arg(request));
    }
    return StoreGeneration(std::move(profile));
}

StoreGeneration StoreGeneration::process(const QStringList &explicitStorePaths)
{
    static const auto selection = [&explicitStorePaths]() -> std::expected<StoreGeneration, Refusal> {
        try {
            return select(explicitStorePaths);
        } catch (const Refusal &failure) {
            return std::unexpected(failure);
        }
    }();
    if (!selection) throw selection.error();
    static const bool bound = [] {
        AppPaths::useProcessProfile(selection->profile());
        return true;
    }();
    Q_UNUSED(bound);
    return *selection;
}

StoreFile StoreGeneration::library(bool create) const
{
    return StoreFile(child(AppPaths::dataDir(m_profile, create), libraryName));
}

StoreFile StoreGeneration::playlists(bool create) const
{
    return StoreFile(child(AppPaths::dataDir(m_profile, create), playlistsName));
}

StoreFile StoreGeneration::history(bool create) const
{
    return StoreFile(child(AppPaths::dataDir(m_profile, create), historyName));
}

StoreFile StoreGeneration::settings(bool create) const
{
    return StoreFile(child(AppPaths::stateDir(m_profile, create), settingsName));
}

QString StoreGeneration::features(bool create) const
{
    return child(AppPaths::dataDir(m_profile, create), featuresName);
}

QString StoreGeneration::artwork(bool create) const
{
    return child(AppPaths::cacheDir(m_profile, create), artworkName);
}
