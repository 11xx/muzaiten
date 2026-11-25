#include "app/AppPaths.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSettings>

#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>

namespace AppPaths {

namespace {

constexpr auto kAppSubdir = "muzaiten";
constexpr auto kConfigFileName = "muzaiten.conf";
std::optional<Profile> processProfile;

class Fd {
public:
    explicit Fd(int fd = -1) : m_fd(fd) {}
    ~Fd() { reset(-1); }
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;
    void reset(int fd)
    {
        if (m_fd >= 0) {
            ::close(m_fd);
        }
        m_fd = fd;
    }
    int get() const { return m_fd; }
    explicit operator bool() const { return m_fd >= 0; }

private:
    int m_fd;
};

bool isManagedDirectory(const Profile &profile, const QString &cleanPath, const char *category, bool explicitOverride)
{
    if (explicitOverride || cleanPath.isEmpty()) {
        return false;
    }
    if (!profile.root.isEmpty()) {
        const QString cleanRoot = QDir::cleanPath(QDir(profile.root).absolutePath());
        const QString expected = QDir::cleanPath(QDir(cleanRoot).filePath(QString::fromLatin1(category)));
        if (cleanPath == expected) {
            return true;
        }
    }
    return QFileInfo(cleanPath).fileName() == QLatin1String(kAppSubdir);
}

void tightenPinnedDir(int parentFd, const char *name)
{
    constexpr mode_t unwanted = 0077 | S_ISUID | S_ISGID | S_ISVTX;
    Fd fd(::openat(parentFd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (fd) {
        struct stat info{};
        if (::fstat(fd.get(), &info) == 0 && S_ISDIR(info.st_mode) && info.st_uid == ::geteuid()
            && (info.st_mode & unwanted) != 0) {
            (void)::fchmod(fd.get(), static_cast<mode_t>(info.st_mode & 0700));
        }
        return;
    }
    if (errno != EACCES) {
        return;
    }
    // Unreadable owner-owned directories (for example mode 0330) reject O_RDONLY;
    // pin the directory inode with O_PATH and strip non-owner bits via /proc/self/fd
    // without granting owner read permission or re-resolving pathnames.
    fd.reset(::openat(parentFd, name, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!fd) {
        return;
    }
    struct stat info{};
    if (::fstat(fd.get(), &info) == 0 && S_ISDIR(info.st_mode) && info.st_uid == ::geteuid()
        && (info.st_mode & unwanted) != 0) {
        char procPath[64];
        std::snprintf(procPath, sizeof(procPath), "/proc/self/fd/%d", fd.get());
        (void)::chmod(procPath, static_cast<mode_t>(info.st_mode & 0700));
    }
}

// Create missing profile directories privately through a pinned parent descriptor.
// Repair permissions on pre-existing directories only when they are Muzaiten-managed
// and reached without traversing symlinks.
QString ensure(const Profile &profile, const QString &dir, const char *category, bool explicitOverride, bool create)
{
    if (!create || dir.isEmpty()) {
        return dir;
    }
    const QString path = QDir::cleanPath(QDir(dir).absolutePath());
    if (path.isEmpty() || !path.startsWith(QLatin1Char('/')) || path == QLatin1String("/")) {
        return dir;
    }
    const QStringList parts = path.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    if (parts.isEmpty()) {
        return dir;
    }
    for (const QString &part : parts) {
        if (part.isEmpty() || part == QLatin1String(".") || part == QLatin1String("..") || part.contains(QChar::Null)) {
            return dir;
        }
    }

    const QString cleanRoot = profile.root.isEmpty()
        ? QString()
        : QDir::cleanPath(QDir(profile.root).absolutePath());
    const bool managed = isManagedDirectory(profile, path, category, explicitOverride);

    Fd parentFd(::open("/", O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (!parentFd) {
        return dir;
    }

    bool sawParentSymlink = false;
    QString walked;
    for (qsizetype i = 0; i + 1 < parts.size(); ++i) {
        const QString &part = parts.at(i);
        walked += QLatin1Char('/');
        walked += part;
        const QByteArray encoded = QFile::encodeName(part);
        int next = ::openat(parentFd.get(), encoded.constData(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next >= 0) {
            parentFd.reset(next);
            continue;
        }
        if (errno == ENOENT) {
            const bool isProfileRoot = !cleanRoot.isEmpty() && walked == cleanRoot;
            const bool made = ::mkdirat(parentFd.get(), encoded.constData(), isProfileRoot ? 0700 : 0777) == 0;
            if (!made && errno != EEXIST) {
                return dir;
            }
            if (made && isProfileRoot) {
                tightenPinnedDir(parentFd.get(), encoded.constData());
            }
            next = ::openat(parentFd.get(), encoded.constData(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (next < 0) {
                return dir;
            }
            parentFd.reset(next);
            continue;
        }
        if (errno == ELOOP || errno == ENOTDIR) {
            struct stat entry{};
            if (::fstatat(parentFd.get(), encoded.constData(), &entry, AT_SYMLINK_NOFOLLOW) != 0
                || !S_ISLNK(entry.st_mode)) {
                return dir;
            }
            // Allow existing directory aliases (such as a symlinked profile root)
            // when creating missing leaves, but never repair pre-existing directories
            // through a symlinked ancestor.
            sawParentSymlink = true;
            next = ::openat(parentFd.get(), encoded.constData(), O_PATH | O_DIRECTORY | O_CLOEXEC);
            if (next < 0) {
                return dir;
            }
            parentFd.reset(next);
            continue;
        }
        return dir;
    }

    const QByteArray encodedLeaf = QFile::encodeName(parts.constLast());
    const bool created = ::mkdirat(parentFd.get(), encodedLeaf.constData(), 0700) == 0;
    if (!created && errno != EEXIST) {
        return dir;
    }
    if (created) {
        tightenPinnedDir(parentFd.get(), encodedLeaf.constData());
        return dir;
    }
    if (managed && !sawParentSymlink) {
        tightenPinnedDir(parentFd.get(), encodedLeaf.constData());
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

struct ResolvedOverride {
    QString path;
    bool isExplicit = false;
};

ResolvedOverride overrideDir(const char *flagProperty, const char *envVar, const QString &root, const char *subdir)
{
    if (qApp != nullptr) {
        const QString flag = qApp->property(flagProperty).toString().trimmed();
        if (!flag.isEmpty()) {
            return {QDir(expandUser(flag)).absolutePath(), true};
        }
    }
    const QString fromEnv = qEnvironmentVariable(envVar).trimmed();
    if (!fromEnv.isEmpty()) {
        return {QDir(expandUser(fromEnv)).absolutePath(), true};
    }
    return {root.isEmpty() ? QString() : QDir(root).filePath(QString::fromLatin1(subdir)), false};
}

QString xdgDir(const char *xdgVar, const char *xdgFallback)
{
    const QString xdg = qEnvironmentVariable(xdgVar).trimmed();
    const QString base = !xdg.isEmpty() ? xdg : QDir::homePath() + QString::fromLatin1(xdgFallback);
    return QDir(base).filePath(QString::fromLatin1(kAppSubdir));
}

ResolvedOverride configuredDataOverride(const QString &root)
{
    return overrideDir("muzaiten.dataDir", "MUZAITEN_DATA_DIR", root, "data");
}

ResolvedOverride configDirectory(const QString &root, const QString &fallback)
{
    auto resolved = overrideDir("muzaiten.configDir", "MUZAITEN_CONFIG_DIR", root, "config");
    if (resolved.path.isEmpty()) {
        resolved.path = fallback;
    }
    return resolved;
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
    const auto fill = [&settings](QString &dir, bool &usesConfig, bool &isExplicit, const QString &fallback, const QString &key) {
        if (!dir.isEmpty()) return;
        usesConfig = true;
        const QString configured = settings ? settings->value(key).toString().trimmed() : QString();
        if (!configured.isEmpty()) {
            isExplicit = true;
            dir = QDir(expandUser(configured)).absolutePath();
        } else {
            isExplicit = false;
            dir = fallback;
        }
    };
    fill(profile.data, profile.dataUsesConfig, profile.dataExplicit, defaults.data, QStringLiteral("paths/data"));
    fill(profile.state, profile.stateUsesConfig, profile.stateExplicit, defaults.state, QStringLiteral("paths/state"));
    fill(profile.cache, profile.cacheUsesConfig, profile.cacheExplicit, defaults.cache, QStringLiteral("paths/cache"));
    return profile;
}

QString profileDir(const Profile &profile, const QString &dir, const char *category, bool usesConfig, bool explicitOverride, bool create)
{
    if (usesConfig) ensure(profile, profile.config, "config", profile.configExplicit, create);
    return ensure(profile, dir, category, explicitOverride, create);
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
    const auto data = configuredDataOverride(root);
    const auto state = overrideDir("muzaiten.stateDir", "MUZAITEN_STATE_DIR", root, "state");
    const auto cache = overrideDir("muzaiten.cacheDir", "MUZAITEN_CACHE_DIR", root, "cache");
    const auto config = configDirectory(root, defaults.config);
    return withConfigDefaults(Profile{
        .root = root,
        .data = data.path,
        .state = state.path,
        .cache = cache.path,
        .config = config.path,
        .dataExplicit = data.isExplicit,
        .stateExplicit = state.isExplicit,
        .cacheExplicit = cache.isExplicit,
        .configExplicit = config.isExplicit,
    }, defaults);
}

void useProcessProfile(const Profile &profile)
{
    Q_ASSERT(!processProfile);
    processProfile = profile;
}

QString requestedDataDir()
{
    const QString root = combinedRoot();
    const auto override = configuredDataOverride(root);
    if (!override.path.isEmpty()) return override.path;
    const auto defaults = xdgProfile();
    const QString file = QDir(configDirectory(root, defaults.config).path).filePath(QString::fromLatin1(kConfigFileName));
    const QSettings settings(file, QSettings::IniFormat);
    return settingPath(&settings, QStringLiteral("paths/data"), defaults.data);
}

QString dataDir(const Profile &profile, bool create)
{
    return profileDir(profile, profile.data, "data", profile.dataUsesConfig, profile.dataExplicit, create);
}

QString stateDir(const Profile &profile, bool create)
{
    return profileDir(profile, profile.state, "state", profile.stateUsesConfig, profile.stateExplicit, create);
}

QString cacheDir(const Profile &profile, bool create)
{
    return profileDir(profile, profile.cache, "cache", profile.cacheUsesConfig, profile.cacheExplicit, create);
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
    const Profile profile = processProfile ? *processProfile : resolveProfile();
    return ensure(profile, profile.config, "config", profile.configExplicit, true);
}

void writeDefaultConfigIfMissing(const Profile &profile)
{
    const QString path = QDir(ensure(profile, profile.config, "config", profile.configExplicit, true))
        .filePath(QString::fromLatin1(kConfigFileName));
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
