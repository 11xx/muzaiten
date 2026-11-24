#include "app/StoreGeneration.h"
#include "domain/HistoryStore.h"

#include <QDir>
#include <QFileInfo>
#include <QFile>

#include <expected>

namespace {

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

void validateDarkProfile(const AppPaths::Profile &profile, const QStringList &explicitStorePaths)
{
    using namespace StorePaths;
    const auto root = isolatedRoot(profile);
    const auto ordinary = AppPaths::ordinaryProfile();
    for (const auto &file : {child(ordinary.data, libraryName), child(ordinary.data, playlistsName),
                             child(ordinary.data, historyName), child(ordinary.state, settingsName)}) {
        if (within(resolvedPath(file), root)) {
            throw StoreGeneration::Refusal(profile.root, QStringLiteral("The isolated state root overlaps the ordinary profile"));
        }
    }
    for (const auto &dir : {profile.root, profile.data, profile.state, profile.cache, profile.config}) {
        contained(dir, root);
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
        checkDatabase(db, root);
    }
    for (const auto &path : {child(profile.config, "muzaiten.conf"), child(profile.config, "radio-profiles.json"),
                             child(profile.config, "radio-taste-seeds.json"), child(profile.config, "radio-taste-seeds.json.lock"),
                             child(profile.data, "extensions-data"), child(profile.state, "extensions"),
                             child(child(profile.root, "data"), "extensions"),
                             child(child(profile.data, "generations"), "selected.cbor"),
                             child(child(profile.data, "generations"), ".selected.cbor.tmp"),
                             child(profile.cache, "extensions"), child(profile.cache, "mpd-artwork"),
                             child(profile.cache, "search-index.cache"), child(profile.state, "muzaiten.lock")}) {
        contained(path, root);
    }
}
}

StoreGeneration StoreGeneration::select()
{
    return select({}, DomainSelection::Enabled);
}

StoreGeneration StoreGeneration::select(const QStringList &explicitStorePaths, DomainSelection domain)
{
    auto profile = AppPaths::resolveProfile();
    const auto request = qEnvironmentVariable("MUZAITEN_STORE_GENERATION").trimmed();
    if (!request.isEmpty() && request != QLatin1String("legacy")) {
        validateDarkProfile(profile, explicitStorePaths);
        using namespace muzaiten::domain;
        if (domain == DomainSelection::Enabled) {
            std::optional<GenerationId> id;
            const bool pointer = request == QLatin1String("selected");
            if (pointer) {
                auto selected = HistoryPath::readSelectedGeneration(profile);
                if (!selected) throw Refusal(profile.root, QString::fromStdString(selected.error().detail));
                id = std::move(selected->generation);
            } else if (auto parsed = GenerationId::parse(request.toStdString())) {
                id = std::move(*parsed);
            }
            if (id) {
                auto path = HistoryPath::checked(profile, *id);
                if (!path) throw Refusal(profile.root, QString::fromStdString(path.error().detail));
                if (path->storesExist()) {
                    const auto genName = QString::fromStdString(id->text());
                    StorePaths::contained(QDir(profile.cache).filePath(QStringLiteral("search-index-%1.cache").arg(genName)),
                                          StorePaths::isolatedRoot(profile));
                    StoreGeneration selection(std::move(profile));
                    selection.m_selected = std::make_shared<const HistoryPath>(std::move(*path));
                    return selection;
                }
                if (pointer)
                    throw Refusal(profile.root, QStringLiteral("Selected store generation '%1' does not exist")
                                                    .arg(QString::fromStdString(id->text())));
            }
        }
        throw Refusal(profile.root, QStringLiteral("Store generation '%1' is unavailable in this build").arg(request));
    }
    return StoreGeneration(std::move(profile));
}

StoreGeneration StoreGeneration::process(const QStringList &explicitStorePaths, DomainSelection domain)
{
    static const auto selection = [&explicitStorePaths, domain]() -> std::expected<StoreGeneration, Refusal> {
        try {
            return select(explicitStorePaths, domain);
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

void StoreGeneration::checkIsolatedProfile() const
{
    validateDarkProfile(m_profile, {});
}

std::shared_ptr<const muzaiten::domain::CorePath> StoreGeneration::selectedCore() const
{
    return m_selected ? std::shared_ptr<const muzaiten::domain::CorePath>(m_selected, &m_selected->corePath())
                      : nullptr;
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

StoreFile StoreGeneration::scrobbleDelivery() const
{
    const auto root = StorePaths::isolatedRoot(m_profile);
    const auto state = AppPaths::stateDir(m_profile, false);
    StorePaths::contained(state, root);
    const auto path = child(state, "scrobble-delivery.sqlite");
    StorePaths::checkDatabase(path, root, true);
    const auto privateMode = [](const QFileInfo &info) {
        return !info.exists() || !(info.permissions() & (QFileDevice::ReadGroup | QFileDevice::WriteGroup |
            QFileDevice::ExeGroup | QFileDevice::ReadOther | QFileDevice::WriteOther | QFileDevice::ExeOther));
    };
    if (!QDir().mkpath(state) || !QFile::setPermissions(state,
            QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner))
        throw Refusal(state, QStringLiteral("Scrobble delivery requires a private state directory"));
    for (const auto &suffix : {QString(), QStringLiteral("-wal"), QStringLiteral("-shm"), QStringLiteral("-journal")}) {
        if (!privateMode(QFileInfo(path + suffix)))
            throw Refusal(path, QStringLiteral("Scrobble delivery database permissions are not private"));
    }
    return StoreFile(path);
}

QString StoreGeneration::features(bool create) const
{
    return child(AppPaths::dataDir(m_profile, create), featuresName);
}

QString StoreGeneration::artwork(bool create) const
{
    return child(AppPaths::cacheDir(m_profile, create), artworkName);
}
