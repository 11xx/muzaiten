#include "app/StoreGeneration.h"
#include "app/LegacySource.h"
#include "domain/HistoryStore.h"
#include "domain/LegacyPreparation.h"

#include <QDir>
#include <QFileInfo>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>

#include <cerrno>
#include <expected>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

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

bool adoptedLegacyPair(const muzaiten::domain::HistoryPath &path)
{
    using namespace muzaiten::domain;
    const auto &core = path.corePath();
    const auto &profile = core.profilePaths();
    const auto generation = QString::fromStdString(core.generationId().text());
    const auto parent = QDir(profile.data).filePath(QStringLiteral("generations"));
    const auto name = child(parent, legacyAdoptionName);
    const auto ref = [name](const QString &reason) { return StoreGeneration::Refusal(name, reason); };
    const int fd = ::open(QFile::encodeName(name).constData(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0 && errno == ENOENT) return false;
    if (fd < 0) throw ref(QStringLiteral("Cannot verify the legacy adoption receipt"));
    QFile file;
    if (!file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
        ::close(fd);
        throw ref(QStringLiteral("Cannot read the legacy adoption receipt"));
    }
    struct stat stamp{};
    if (::fstat(fd, &stamp) != 0 || !S_ISREG(stamp.st_mode) || stamp.st_uid != ::geteuid() ||
        stamp.st_nlink != 1 || (stamp.st_mode & 077) || stamp.st_size <= 0 || stamp.st_size > 1024 * 1024)
        throw ref(QStringLiteral("Invalid legacy adoption receipt"));
    const auto receipt = QJsonDocument::fromJson(file.read(stamp.st_size)).object();
    if (receipt["schema"] != QStringLiteral("muzaiten-legacy-preparation/2") ||
        receipt["input"].toObject()["home"] != profile.root)
        throw ref(QStringLiteral("Invalid legacy adoption receipt"));
    if (receipt["generation"] != generation) return false;
    const auto directory = QFile::encodeName(QDir(parent).filePath(generation));
    if (::lstat(directory.constData(), &stamp) != 0 || !S_ISDIR(stamp.st_mode) || stamp.st_uid != ::geteuid() ||
        (stamp.st_mode & 077) || receipt["generation_identity"] !=
            QStringLiteral("%1:%2").arg(qulonglong(stamp.st_dev)).arg(qulonglong(stamp.st_ino)))
        throw ref(QStringLiteral("Adopted legacy generation directory was replaced"));
    return true;
}
}

LegacySource::ProfileLease::ProfileLease(const StoreGeneration &generation, bool create)
{
    const auto path = AppPaths::stateDir(generation.profile(), create);
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0 && !create && errno == ENOENT) return;
    if (fd >= 0 && ::flock(fd, LOCK_SH | LOCK_NB) == 0) {
        m_fd = fd;
        return;
    }
    if (fd >= 0) ::close(fd);
    throw StoreGeneration::Refusal(path, QStringLiteral("Cannot acquire the profile lease. Close Muzaiten and offline tools."));
}

LegacySource::ProfileLease::~ProfileLease()
{
    if (m_fd >= 0) ::close(m_fd);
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
            auto selectorLease = std::make_shared<LegacySource::ProfileLease>(StoreGeneration(profile), false);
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
                    if (adoptedLegacyPair(*path)) {
                        const auto root = QDir(selection.m_profile.data).filePath(
                            QStringLiteral("generations/") + genName + QStringLiteral("/bridge-runtime"));
                        const auto native = StorePaths::contained(root, StorePaths::isolatedRoot(selection.m_profile));
                        if (native != StorePaths::absolute(root))
                            throw Refusal(root, QStringLiteral("The bridge runtime directory uses an alias"));
                        selection.m_bridgeRuntime = AppPaths::Profile{root, child(root, "data"), child(root, "state"),
                            child(root, "cache"), child(root, "config")};
                        validateDarkProfile(*selection.m_bridgeRuntime, {});
                    }
                    selection.m_selected = std::make_shared<const HistoryPath>(std::move(*path));
                    selection.m_selectorLease = std::move(selectorLease);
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
        AppPaths::useProcessProfile(selection->runtimeProfile());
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
    return StoreFile(child(AppPaths::dataDir(runtimeProfile(), create), libraryName));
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
    return StoreFile(child(AppPaths::stateDir(runtimeProfile(), create), settingsName));
}

StoreFile StoreGeneration::scrobbleDelivery() const
{
    const auto root = StorePaths::isolatedRoot(runtimeProfile());
    const auto state = AppPaths::stateDir(runtimeProfile(), false);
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
