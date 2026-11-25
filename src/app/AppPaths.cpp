#include "app/AppPaths.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSettings>

#include <cerrno>
#include <fcntl.h>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>

namespace AppPaths {

namespace {

constexpr auto kAppSubdir = "muzaiten";
constexpr auto kConfigFileName = "muzaiten.conf";
std::optional<Profile> processProfile;

// Create Muzaiten's leaf profile directory with owner-only permissions and
// tighten an existing user-owned non-symlink directory without following symlinks.
QString ensure(const QString &dir, bool create)
{
    if (!create || dir.isEmpty()) {
        return dir;
    }
    const QString path = QDir::cleanPath(QDir(dir).absolutePath());
    if (path.isEmpty() || path == QLatin1String("/")) {
        return dir;
    }
    const QString parent = QFileInfo(path).path();
    if (!parent.isEmpty() && parent != path) {
        QDir().mkpath(parent);
    }
    const QByteArray encoded = QFile::encodeName(path);
    if (::mkdir(encoded.constData(), 0700) != 0 && errno != EEXIST) {
        return dir;
    }
    const int fd = ::open(encoded.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd >= 0) {
        struct stat info{};
        if (::fstat(fd, &info) == 0 && S_ISDIR(info.st_mode) && info.st_uid == ::geteuid()
            && (info.st_mode & 0077) != 0) {
            (void)::fchmod(fd, static_cast<mode_t>(info.st_mode & 0700));
        }
        ::close(fd);
    }
    return dir;
}

QString expandUser(const QString &path)
{
    if (path == QStringLiteral("~")) {
        return QDir::homePath();
    }
    if (path.startsWith(QStringLiteral("~/"))) {
        return QDir::homePath() + path.mid(1);
    }
    return path;
}

// --state-root flag / MUZAITEN_STATE_ROOT env / --dev-state shortcut -> a single
// root under which every category lives as <root>/<category>. Empty if unset.
QString combinedRoot()
{
    if (qApp != nullptr) {
        const QString cliRoot = qApp->property("muzaiten.stateRoot").toString().trimmed();
        if (!cliRoot.isEmpty()) {
            return QDir(expandUser(cliRoot)).absolutePath();
        }
    }
    const QString envRoot = qEnvironmentVariable("MUZAITEN_STATE_ROOT").trimmed();
    if (!envRoot.isEmpty()) {
        return QDir(expandUser(envRoot)).absolutePath();
    }
    const bool dev = (qApp != nullptr && qApp->property("muzaiten.devState").toBool())
        || qEnvironmentVariableIsSet("MUZAITEN_DEV_STATE");
    if (dev) {
        // CWD-relative on purpose: the dev store is the same ./dev-state regardless
        // of which build directory the binary lives in.
        return QDir(QStringLiteral("dev-state")).absolutePath();
    }
    return {};
}

QString overrideDir(const char *flagProperty, const char *envVar, const QString &root, const char *subdir)
{
    if (qApp != nullptr) {
        const QString flag = qApp->property(flagProperty).toString().trimmed();
        if (!flag.isEmpty()) {
            return QDir(expandUser(flag)).absolutePath();
        }
    }
    const QString fromEnv = qEnvironmentVariable(envVar).trimmed();
    if (!fromEnv.isEmpty()) {
        return QDir(expandUser(fromEnv)).absolutePath();
    }
    return root.isEmpty() ? QString() : QDir(root).filePath(QString::fromLatin1(subdir));
}

QString xdgDir(const char *xdgVar, const char *xdgFallback)
{
    const QString xdg = qEnvironmentVariable(xdgVar).trimmed();
    const QString base = !xdg.isEmpty() ? xdg : QDir::homePath() + QString::fromLatin1(xdgFallback);
    return QDir(base).filePath(QString::fromLatin1(kAppSubdir));
}

QString configuredDataOverride(const QString &root)
{
    return overrideDir("muzaiten.dataDir", "MUZAITEN_DATA_DIR", root, "data");
}

QString configDirectory(const QString &root, const QString &fallback)
{
    const QString path = overrideDir("muzaiten.configDir", "MUZAITEN_CONFIG_DIR", root, "config");
    return path.isEmpty() ? fallback : path;
}

QString settingPath(const QSettings *settings, const QString &key, const QString &fallback)
{
    const QString value = settings ? settings->value(key).toString().trimmed() : QString();
    return value.isEmpty() ? fallback : QDir(expandUser(value)).absolutePath();
}

Profile withConfigDefaults(Profile profile, const Profile &defaults)
{
    const QString file = QDir(profile.config).filePath(QString::fromLatin1(kConfigFileName));
    std::optional<QSettings> settings;
    if ((profile.data.isEmpty() || profile.state.isEmpty() || profile.cache.isEmpty()) && QFileInfo::exists(file)) {
        settings.emplace(file, QSettings::IniFormat);
    }
    const auto fill = [&settings](QString &dir, bool &usesConfig, const QString &fallback, const QString &key) {
        if (!dir.isEmpty()) return;
        usesConfig = true;
        dir = settingPath(settings ? &*settings : nullptr, key, fallback);
    };
    fill(profile.data, profile.dataUsesConfig, defaults.data, QStringLiteral("paths/data"));
    fill(profile.state, profile.stateUsesConfig, defaults.state, QStringLiteral("paths/state"));
    fill(profile.cache, profile.cacheUsesConfig, defaults.cache, QStringLiteral("paths/cache"));
    return profile;
}

QString profileDir(const Profile &profile, const QString &dir, bool usesConfig, bool create)
{
    if (usesConfig) ensure(profile.config, create);
    return ensure(dir, create);
}

} // namespace

Profile xdgProfile()
{
    return {{}, xdgDir("XDG_DATA_HOME", "/.local/share"), xdgDir("XDG_STATE_HOME", "/.local/state"),
        xdgDir("XDG_CACHE_HOME", "/.cache"), xdgDir("XDG_CONFIG_HOME", "/.config")};
}

Profile ordinaryProfile()
{
    const auto defaults = xdgProfile();
    return withConfigDefaults(Profile{.root = {}, .data = {}, .state = {}, .cache = {}, .config = defaults.config}, defaults);
}

Profile resolveProfile()
{
    const auto defaults = xdgProfile();
    const QString root = combinedRoot();
    return withConfigDefaults({root,
        configuredDataOverride(root),
        overrideDir("muzaiten.stateDir", "MUZAITEN_STATE_DIR", root, "state"),
        overrideDir("muzaiten.cacheDir", "MUZAITEN_CACHE_DIR", root, "cache"),
        configDirectory(root, defaults.config)}, defaults);
}

void useProcessProfile(const Profile &profile)
{
    Q_ASSERT(!processProfile);
    processProfile = profile;
}

QString requestedDataDir()
{
    const QString root = combinedRoot();
    const QString path = configuredDataOverride(root);
    if (!path.isEmpty()) return path;
    const auto defaults = xdgProfile();
    const QString file = QDir(configDirectory(root, defaults.config)).filePath(QString::fromLatin1(kConfigFileName));
    const QSettings settings(file, QSettings::IniFormat);
    return settingPath(&settings, QStringLiteral("paths/data"), defaults.data);
}

QString dataDir(const Profile &profile, bool create)
{
    return profileDir(profile, profile.data, profile.dataUsesConfig, create);
}

QString stateDir(const Profile &profile, bool create)
{
    return profileDir(profile, profile.state, profile.stateUsesConfig, create);
}

QString cacheDir(const Profile &profile, bool create)
{
    return profileDir(profile, profile.cache, profile.cacheUsesConfig, create);
}

QString stateDir()
{
    return stateDir(processProfile ? *processProfile : resolveProfile(), true);
}

QString cacheDir()
{
    return cacheDir(processProfile ? *processProfile : resolveProfile(), true);
}

QString configDir()
{
    return ensure(processProfile ? processProfile->config : resolveProfile().config, true);
}

void writeDefaultConfigIfMissing(const Profile &profile)
{
    const QString path = QDir(ensure(profile.config, true)).filePath(QString::fromLatin1(kConfigFileName));
    if (QFileInfo::exists(path)) {
        return;
    }
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        return;
    }
    // A fully-commented template: it has no effect until a user uncomments a key.
    // CLI flags and environment variables always override these values.
    file.write(
        "# muzaiten configuration (INI). Values here are used only when the matching\n"
        "# CLI flag or environment variable is not set; flags and env vars win.\n"
        "\n"
        "[paths]\n"
        "# Library database (default: $XDG_DATA_HOME/muzaiten or ~/.local/share/muzaiten).\n"
        "#data = ~/Music/muzaiten\n"
        "# UI preferences + session state (default: $XDG_STATE_HOME/muzaiten or ~/.local/state/muzaiten).\n"
        "#state = ~/.local/state/muzaiten\n"
        "# Artwork cache (default: $XDG_CACHE_HOME/muzaiten or ~/.cache/muzaiten).\n"
        "#cache = ~/.cache/muzaiten\n");
    file.close();
}

} // namespace AppPaths
