#include "app/AppPaths.h"

#include "native/Fs.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QHash>
#include <QList>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <optional>
#include <pwd.h>
#include <string>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

namespace AppPaths {

namespace {

constexpr auto kAppSubdir = "muzaiten";
constexpr auto kConfigFileName = "muzaiten.conf";
std::optional<Profile> processProfile;

QString homeDirPath()
{
    if (const char *home = std::getenv("HOME"); home != nullptr && home[0] == '/') {
        return QString::fromUtf8(home);
    }
    if (const passwd *pw = ::getpwuid(::getuid()); pw != nullptr && pw->pw_dir != nullptr && pw->pw_dir[0] == '/') {
        return QString::fromUtf8(pw->pw_dir);
    }
    return {};
}

QString cleanAbsolutePath(const QString &dir)
{
    if (dir.isEmpty()) return {};
    std::error_code ec;
    std::string out = std::filesystem::absolute(std::filesystem::path(dir.toStdString()), ec).lexically_normal().string();
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return QString::fromStdString(out);
}

QString joinPath(const QString &dir, const QString &child)
{
    if (dir.isEmpty()) return child;
    if (child.isEmpty()) return dir;
    if (child.startsWith(QLatin1Char('/'))) return child;
    return dir.endsWith(QLatin1Char('/')) ? (dir + child) : (dir + QLatin1Char('/') + child);
}

QHash<QString, QString> readIniFile(const QString &path)
{
    QHash<QString, QString> out;
    std::ifstream in(path.toStdString());
    if (!in.is_open()) return out;
    QString section;
    bool first = true;
    for (std::string raw; std::getline(in, raw);) {
        QString line = QString::fromUtf8(raw.data(), static_cast<qsizetype>(raw.size()));
        if (first) {
            first = false;
            if (line.startsWith(QChar(0xFEFF))) line.remove(0, 1);
        }
        line = line.trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#')) || line.startsWith(QLatin1Char(';'))) continue;
        if (line.startsWith(QLatin1Char('['))) {
            const qsizetype close = line.indexOf(QLatin1Char(']'));
            if (close > 0) {
                section = line.mid(1, close - 1).trimmed();
                if (section.compare(QLatin1String("General"), Qt::CaseInsensitive) == 0) section.clear();
            }
            continue;
        }
        const qsizetype eq = line.indexOf(QLatin1Char('='));
        if (eq <= 0) continue;
        const QString key = line.left(eq).trimmed();
        QString val = line.mid(eq + 1).trimmed();
        if (val.size() >= 2 && val.front() == QLatin1Char('"') && val.back() == QLatin1Char('"')) {
            QString unescaped;
            unescaped.reserve(val.size() - 2);
            for (qsizetype i = 1; i + 1 < val.size(); ++i) {
                if (val.at(i) == QLatin1Char('\\') && i + 2 < val.size()) {
                    ++i;
                    const QChar esc = val.at(i);
                    if (esc == QLatin1Char('n')) unescaped.append(QLatin1Char('\n'));
                    else if (esc == QLatin1Char('t')) unescaped.append(QLatin1Char('\t'));
                    else if (esc == QLatin1Char('r')) unescaped.append(QLatin1Char('\r'));
                    else unescaped.append(esc);
                } else {
                    unescaped.append(val.at(i));
                }
            }
            val = unescaped;
        }
        const QString fullKey = section.isEmpty() ? key : (section + QLatin1Char('/') + key);
        out.insert(fullKey, val);
    }
    return out;
}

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

struct DirId {
    dev_t dev = 0;
    ino_t ino = 0;
    bool operator==(const DirId &) const = default;
};

struct TargetPath {
    QString cleanPath;
    DirId anchor{};
    QList<QByteArray> missingSuffix;
    bool valid = false;
};

struct ProfileTargets {
    std::vector<TargetPath> targets;
    bool hasUnresolved = false;
};

struct WalkAnchor {
    DirId dir{};
    qsizetype depth = 0;
};

QList<QByteArray> splitRawPath(const QByteArray &rawPath)
{
    QList<QByteArray> parts;
    qsizetype start = 0;
    const qsizetype size = rawPath.size();
    while (start < size) {
        while (start < size && rawPath.at(start) == '/') {
            ++start;
        }
        if (start >= size) {
            break;
        }
        qsizetype end = start;
        while (end < size && rawPath.at(end) != '/') {
            ++end;
        }
        parts.append(rawPath.mid(start, end - start));
        start = end;
    }
    return parts;
}

bool isValidComponent(const QByteArray &part)
{
    return !part.isEmpty() && part != "." && part != ".." && !part.contains('\0');
}

std::optional<QByteArray> readSymlinkTarget(int dirFd, const char *name)
{
    QByteArray buf(4097, '\0');
    const ssize_t len = ::readlinkat(dirFd, name, buf.data(), buf.size());
    if (len <= 0 || len >= buf.size()) {
        return std::nullopt;
    }
    return buf.left(len);
}

// Resolve a directory path to the physical (st_dev, st_ino) identity of its deepest
// existing directory ancestor plus any remaining missing raw path components.
TargetPath resolveTargetPath(const QString &dir)
{
    TargetPath result;
    if (dir.isEmpty()) {
        return result;
    }
    const QString path = cleanAbsolutePath(dir);
    if (path.isEmpty() || !path.startsWith(QLatin1Char('/'))) {
        return result;
    }
    result.cleanPath = path;
    const QByteArray rawPath = path.toUtf8();
    if (rawPath.isEmpty() || !rawPath.startsWith('/')) {
        return {};
    }
    QList<QByteArray> pending = splitRawPath(rawPath);
    for (const QByteArray &part : pending) {
        if (!isValidComponent(part)) {
            return {};
        }
    }

    Fd curFd(::open("/", O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (!curFd) {
        return result;
    }
    struct stat info{};
    if (::fstat(curFd.get(), &info) != 0) {
        return result;
    }
    result.anchor = {info.st_dev, info.st_ino};

    constexpr int kMaxSymlinks = 40;
    int symlinksFollowed = 0;
    QList<QByteArray> suffix;
    qsizetype index = 0;
    while (index < pending.size()) {
        const QByteArray part = pending.at(index);
        if (part.isEmpty() || part == ".") {
            ++index;
            continue;
        }
        if (part.contains('\0')) {
            return result;
        }
        if (part == "..") {
            if (!suffix.isEmpty()) {
                suffix.removeLast();
                ++index;
                continue;
            }
            const int parent = ::openat(curFd.get(), "..", O_PATH | O_DIRECTORY | O_CLOEXEC);
            if (parent < 0 || ::fstat(parent, &info) != 0) {
                if (parent >= 0) {
                    ::close(parent);
                }
                return result;
            }
            curFd.reset(parent);
            result.anchor = {info.st_dev, info.st_ino};
            ++index;
            continue;
        }
        if (!suffix.isEmpty()) {
            suffix.append(part);
            ++index;
            continue;
        }
        const int next = ::openat(curFd.get(), part.constData(), O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (next >= 0) {
            if (::fstat(next, &info) != 0) {
                ::close(next);
                return result;
            }
            curFd.reset(next);
            result.anchor = {info.st_dev, info.st_ino};
            ++index;
            continue;
        }
        if (errno == ENOENT) {
            struct stat entry{};
            if (::fstatat(curFd.get(), part.constData(), &entry, AT_SYMLINK_NOFOLLOW) == 0) {
                if (!S_ISLNK(entry.st_mode) || ++symlinksFollowed > kMaxSymlinks) {
                    return result;
                }
                // Expand dangling symlinks as raw POSIX bytes so aliases pointing into
                // missing directories resolve to the exact physical anchor and suffix.
                const auto linkTarget = readSymlinkTarget(curFd.get(), part.constData());
                if (!linkTarget) {
                    return result;
                }
                if (linkTarget->startsWith('/')) {
                    const int rootFd = ::open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
                    if (rootFd < 0 || ::fstat(rootFd, &info) != 0) {
                        if (rootFd >= 0) {
                            ::close(rootFd);
                        }
                        return result;
                    }
                    curFd.reset(rootFd);
                    result.anchor = {info.st_dev, info.st_ino};
                }
                QList<QByteArray> nextPending = splitRawPath(*linkTarget);
                for (qsizetype rest = index + 1; rest < pending.size(); ++rest) {
                    nextPending.append(pending.at(rest));
                }
                pending = std::move(nextPending);
                index = 0;
                continue;
            }
            if (errno != ENOENT) {
                return result;
            }
            suffix.append(part);
            ++index;
            continue;
        }
        return result;
    }

    result.missingSuffix = std::move(suffix);
    result.valid = true;
    return result;
}

ProfileTargets profileDirectoryTargets(const Profile &profile)
{
    ProfileTargets result;
    result.targets.reserve(5);
    for (const QString *candidate : {&profile.root, &profile.data, &profile.state, &profile.cache, &profile.config}) {
        if (candidate->isEmpty()) {
            continue;
        }
        TargetPath target = resolveTargetPath(*candidate);
        if (!target.valid) {
            result.hasUnresolved = true;
            continue;
        }
        if (target.cleanPath == QLatin1String("/")) {
            continue;
        }
        const bool duplicate = std::ranges::any_of(result.targets, [&target](const TargetPath &existing) {
            return existing.anchor == target.anchor && existing.missingSuffix == target.missingSuffix;
        });
        if (!duplicate) {
            result.targets.push_back(std::move(target));
        }
    }
    return result;
}

std::vector<TargetPath> explicitDirectoryTargets(const Profile &profile)
{
    struct CategoryEntry {
        const QString *path;
        bool isExplicit;
    };
    std::vector<TargetPath> targets;
    targets.reserve(4 + static_cast<size_t>(profile.protectedExplicitPaths.size()));
    const auto addTarget = [&targets](const QString &path) {
        if (path.isEmpty()) {
            return;
        }
        TargetPath target = resolveTargetPath(path);
        if (!target.cleanPath.isEmpty()) {
            targets.push_back(std::move(target));
        }
    };
    const CategoryEntry entries[] = {
        {&profile.data, profile.dataExplicit},
        {&profile.state, profile.stateExplicit},
        {&profile.cache, profile.cacheExplicit},
        {&profile.config, profile.configExplicit},
    };
    for (const auto &entry : entries) {
        if (entry.isExplicit) {
            addTarget(*entry.path);
        }
    }
    for (const QString &protectedPath : profile.protectedExplicitPaths) {
        addTarget(protectedPath);
    }
    return targets;
}

bool matchesProfileTarget(const std::vector<TargetPath> &targets,
                          const std::vector<WalkAnchor> &anchors,
                          const QList<QByteArray> &relPath,
                          const QByteArray &nextPart)
{
    for (const WalkAnchor &walk : anchors) {
        const qsizetype suffixLen = relPath.size() - walk.depth + 1;
        if (suffixLen <= 0) {
            continue;
        }
        for (const TargetPath &target : targets) {
            if (!target.valid || target.anchor != walk.dir || target.missingSuffix.size() != suffixLen) {
                continue;
            }
            bool same = true;
            for (qsizetype k = 0; k + 1 < suffixLen; ++k) {
                if (target.missingSuffix.at(k) != relPath.at(walk.depth + k)) {
                    same = false;
                    break;
                }
            }
            if (same && target.missingSuffix.constLast() == nextPart) {
                return true;
            }
        }
    }
    return false;
}

bool isExplicitDirId(const std::vector<TargetPath> &explicitTargets, const DirId &id)
{
    return std::ranges::any_of(explicitTargets, [&id](const TargetPath &target) {
        return target.valid && target.missingSuffix.isEmpty() && target.anchor == id;
    });
}

bool isManagedDirectory(const Profile &profile, const QString &cleanPath, const char *category, bool explicitOverride,
                        const std::vector<TargetPath> &explicitTargets)
{
    if (explicitOverride || cleanPath.isEmpty()) {
        return false;
    }
    const bool sharesExplicitPath = std::ranges::any_of(explicitTargets, [&cleanPath](const TargetPath &target) {
        return target.cleanPath == cleanPath;
    });
    if (sharesExplicitPath) {
        return false;
    }
    if (!profile.root.isEmpty()) {
        const QString cleanRoot = cleanAbsolutePath(profile.root);
        const QString expected = cleanAbsolutePath(joinPath(cleanRoot, QString::fromLatin1(category)));
        if (cleanPath == expected) {
            return true;
        }
    }
    const auto leaf = std::filesystem::path(cleanPath.toStdString()).filename().string();
    return QString::fromStdString(leaf) == QLatin1String(kAppSubdir);
}

bool chmodPinnedPathFd(int fd, mode_t mode)
{
#if defined(SYS_fchmodat2) && defined(AT_EMPTY_PATH)
    if (::syscall(SYS_fchmodat2, fd, "", mode, AT_EMPTY_PATH) == 0) {
        return true;
    }
    if (errno != ENOSYS && errno != EINVAL && errno != EOPNOTSUPP) {
        return false;
    }
#endif
    char procPath[64];
    std::snprintf(procPath, sizeof(procPath), "/proc/self/fd/%d", fd);
    return ::chmod(procPath, mode) == 0;
}

bool tightenPinnedDir(int parentFd, const char *name, const std::vector<TargetPath> &explicitTargets, QString *error)
{
    constexpr mode_t unwanted = 0077 | S_ISUID | S_ISGID | S_ISVTX;
    const auto fail = [error](int err) {
        if (error && error->isEmpty()) {
            *error = QStringLiteral("Could not tighten storage directory permissions: %1")
                         .arg(QString::fromLocal8Bit(std::strerror(err)));
        }
        return false;
    };

    Fd fd(::openat(parentFd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (fd) {
        struct stat info{};
        if (::fstat(fd.get(), &info) != 0) {
            return fail(errno);
        }
        if (!S_ISDIR(info.st_mode) || info.st_uid != ::geteuid()
            || isExplicitDirId(explicitTargets, {info.st_dev, info.st_ino})
            || (info.st_mode & unwanted) == 0) {
            return true;
        }
        if (::fchmod(fd.get(), static_cast<mode_t>(info.st_mode & 0700)) != 0) {
            return fail(errno);
        }
        return true;
    }
    if (errno != EACCES) {
        return true;
    }
    // Unreadable owner-owned directories (for example mode 0330) reject O_RDONLY;
    // pin the directory inode with O_PATH and strip non-owner bits through the
    // descriptor without granting owner read permission or re-resolving pathnames.
    fd.reset(::openat(parentFd, name, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!fd) {
        return fail(errno);
    }
    struct stat info{};
    if (::fstat(fd.get(), &info) != 0) {
        return fail(errno);
    }
    if (!S_ISDIR(info.st_mode) || info.st_uid != ::geteuid()
        || isExplicitDirId(explicitTargets, {info.st_dev, info.st_ino})
        || (info.st_mode & unwanted) == 0) {
        return true;
    }
    if (!chmodPinnedPathFd(fd.get(), static_cast<mode_t>(info.st_mode & 0700))) {
        return fail(errno);
    }
    return true;
}

// Create missing profile directories privately through a pinned parent descriptor.
// Repair permissions on pre-existing directories only when they are Muzaiten-managed,
// not explicitly selected by any profile category, and reached without traversing symlinks.
QString ensure(const Profile &profile, const QString &dir, const char *category, bool explicitOverride, bool create,
               QString *error = nullptr)
{
    if (!create || dir.isEmpty()) {
        return dir;
    }
    const QString path = cleanAbsolutePath(dir);
    if (path.isEmpty() || !path.startsWith(QLatin1Char('/')) || path == QLatin1String("/")) {
        return dir;
    }
    const QByteArray rawPath = path.toUtf8();
    if (rawPath.isEmpty() || !rawPath.startsWith('/')) {
        return dir;
    }
    const QList<QByteArray> parts = splitRawPath(rawPath);
    if (parts.isEmpty()) {
        return dir;
    }
    for (const QByteArray &part : parts) {
        if (!isValidComponent(part)) {
            return dir;
        }
    }

    const std::vector<TargetPath> explicitTargets = explicitDirectoryTargets(profile);
    const bool managed = isManagedDirectory(profile, path, category, explicitOverride, explicitTargets);

    Fd parentFd(::open("/", O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (!parentFd) {
        return dir;
    }
    struct stat rootInfo{};
    if (::fstat(parentFd.get(), &rootInfo) != 0) {
        return dir;
    }

    QList<QByteArray> pending = parts;
    QList<QByteArray> relPath;
    relPath.reserve(pending.size());
    bool sawSymlink = false;
    constexpr int kMaxSymlinks = 40;
    int symlinksFollowed = 0;
    std::vector<WalkAnchor> walkAnchors;
    walkAnchors.reserve(static_cast<size_t>(pending.size()) + 1);
    walkAnchors.push_back({{rootInfo.st_dev, rootInfo.st_ino}, 0});

    qsizetype index = 0;
    const auto expandSymlink = [&](const QByteArray &name, qsizetype currentIndex) -> bool {
        if (++symlinksFollowed > kMaxSymlinks) {
            return false;
        }
        const auto linkTarget = readSymlinkTarget(parentFd.get(), name.constData());
        if (!linkTarget) {
            return false;
        }
        sawSymlink = true;
        if (linkTarget->startsWith('/')) {
            const int rootFd = ::open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
            struct stat info{};
            if (rootFd < 0 || ::fstat(rootFd, &info) != 0) {
                if (rootFd >= 0) {
                    ::close(rootFd);
                }
                return false;
            }
            parentFd.reset(rootFd);
            relPath.clear();
            walkAnchors.clear();
            walkAnchors.push_back({{info.st_dev, info.st_ino}, 0});
        } else {
            struct stat info{};
            if (::fstat(parentFd.get(), &info) != 0) {
                return false;
            }
            relPath.clear();
            walkAnchors.clear();
            walkAnchors.push_back({{info.st_dev, info.st_ino}, 0});
        }
        QList<QByteArray> nextPending;
        for (const QByteArray &comp : splitRawPath(*linkTarget)) {
            if (comp.isEmpty() || comp == ".") {
                continue;
            }
            if (comp.contains('\0')) {
                return false;
            }
            nextPending.append(comp);
        }
        for (qsizetype rest = currentIndex + 1; rest < pending.size(); ++rest) {
            nextPending.append(pending.at(rest));
        }
        pending = std::move(nextPending);
        index = 0;
        return true;
    };

    while (index < pending.size()) {
        const QByteArray part = pending.at(index);
        if (part.isEmpty() || part == ".") {
            ++index;
            continue;
        }
        if (part.contains('\0')) {
            return dir;
        }
        const bool isLast = (index + 1 == pending.size());
        if (part == "..") {
            const int parent = ::openat(parentFd.get(), "..", O_PATH | O_DIRECTORY | O_CLOEXEC);
            if (parent < 0) {
                return dir;
            }
            struct stat info{};
            if (::fstat(parent, &info) != 0) {
                ::close(parent);
                return dir;
            }
            parentFd.reset(parent);
            const DirId upId{info.st_dev, info.st_ino};
            if (!relPath.isEmpty()) {
                relPath.removeLast();
                while (!walkAnchors.empty() && walkAnchors.back().depth > relPath.size()) {
                    walkAnchors.pop_back();
                }
                if (walkAnchors.empty() || walkAnchors.back().depth < relPath.size()) {
                    walkAnchors.push_back({upId, relPath.size()});
                } else if (walkAnchors.back().dir != upId) {
                    relPath.clear();
                    walkAnchors.clear();
                    walkAnchors.push_back({upId, 0});
                }
            } else {
                walkAnchors.clear();
                walkAnchors.push_back({upId, 0});
            }
            ++index;
            continue;
        }

        if (isLast) {
            const bool created = ::mkdirat(parentFd.get(), part.constData(), 0700) == 0;
            if (created) {
                return dir;
            }
            if (errno != EEXIST) {
                return dir;
            }
            struct stat entry{};
            if (::fstatat(parentFd.get(), part.constData(), &entry, AT_SYMLINK_NOFOLLOW) == 0
                && S_ISLNK(entry.st_mode)) {
                Fd targetFd(::openat(parentFd.get(), part.constData(), O_PATH | O_DIRECTORY | O_CLOEXEC));
                if (targetFd) {
                    return dir;
                }
                if (errno == ENOENT) {
                    if (!expandSymlink(part, index)) {
                        return dir;
                    }
                    continue;
                }
                return dir;
            }
            if (managed && !sawSymlink) {
                tightenPinnedDir(parentFd.get(), part.constData(), explicitTargets, error);
            }
            return dir;
        }

        int next = ::openat(parentFd.get(), part.constData(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next >= 0) {
            struct stat info{};
            if (::fstat(next, &info) != 0) {
                ::close(next);
                return dir;
            }
            parentFd.reset(next);
            relPath.append(part);
            walkAnchors.push_back({{info.st_dev, info.st_ino}, relPath.size()});
            ++index;
            continue;
        }
        if (errno == ENOENT) {
            // Re-resolve profile targets against live physical directory identities so
            // newly created parents re-entered through aliases still match reliably.
            const ProfileTargets profileTargets = profileDirectoryTargets(profile);
            const bool isProfileDir = profileTargets.hasUnresolved
                || matchesProfileTarget(profileTargets.targets, walkAnchors, relPath, part);
            const bool made = ::mkdirat(parentFd.get(), part.constData(), isProfileDir ? 0700 : 0777) == 0;
            if (!made && errno != EEXIST) {
                return dir;
            }
            next = ::openat(parentFd.get(), part.constData(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (next < 0) {
                return dir;
            }
            struct stat info{};
            if (::fstat(next, &info) != 0) {
                ::close(next);
                return dir;
            }
            relPath.append(part);
            walkAnchors.push_back({{info.st_dev, info.st_ino}, relPath.size()});
            parentFd.reset(next);
            ++index;
            continue;
        }
        if (errno == ELOOP || errno == ENOTDIR) {
            struct stat entry{};
            if (::fstatat(parentFd.get(), part.constData(), &entry, AT_SYMLINK_NOFOLLOW) != 0
                || !S_ISLNK(entry.st_mode)) {
                return dir;
            }
            // Allow existing or dangling directory aliases when creating missing
            // directories, but never repair pre-existing directories through symlinks.
            sawSymlink = true;
            next = ::openat(parentFd.get(), part.constData(), O_PATH | O_DIRECTORY | O_CLOEXEC);
            if (next >= 0) {
                struct stat info{};
                if (::fstat(next, &info) != 0) {
                    ::close(next);
                    return dir;
                }
                parentFd.reset(next);
                relPath.clear();
                walkAnchors.clear();
                walkAnchors.push_back({{info.st_dev, info.st_ino}, 0});
                ++index;
                continue;
            }
            if (errno == ENOENT) {
                if (!expandSymlink(part, index)) {
                    return dir;
                }
                continue;
            }
            return dir;
        }
        return dir;
    }
    return dir;
}

QString expandUser(const QString &path)
{
    if (path == QStringLiteral("~")) {
        return homeDirPath();
    }
    if (path.startsWith(QStringLiteral("~/"))) {
        return homeDirPath() + path.mid(1);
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
            return cleanAbsolutePath(expandUser(cliRoot));
        }
    }
    const QString envRoot = qEnvironmentVariable("MUZAITEN_STATE_ROOT").trimmed();
    if (!envRoot.isEmpty()) {
        return cleanAbsolutePath(expandUser(envRoot));
    }
    const bool dev = (qApp != nullptr && qApp->property("muzaiten.devState").toBool())
        || qEnvironmentVariableIsSet("MUZAITEN_DEV_STATE");
    if (dev) {
        // CWD-relative on purpose: the dev store is the same ./dev-state regardless
        // of which build directory the binary lives in.
        return cleanAbsolutePath(QStringLiteral("dev-state"));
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
            return {cleanAbsolutePath(expandUser(flag)), true};
        }
    }
    const QString fromEnv = qEnvironmentVariable(envVar).trimmed();
    if (!fromEnv.isEmpty()) {
        return {cleanAbsolutePath(expandUser(fromEnv)), true};
    }
    return {root.isEmpty() ? QString() : joinPath(root, QString::fromLatin1(subdir)), false};
}

QString xdgDir(const char *xdgVar, const char *xdgFallback)
{
    const QString xdg = qEnvironmentVariable(xdgVar).trimmed();
    const QString base = !xdg.isEmpty() ? xdg : homeDirPath() + QString::fromLatin1(xdgFallback);
    return joinPath(base, QString::fromLatin1(kAppSubdir));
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

QString settingPath(const QHash<QString, QString> *settings, const QString &key, const QString &fallback)
{
    const QString value = settings ? settings->value(key).trimmed() : QString();
    return value.isEmpty() ? fallback : cleanAbsolutePath(expandUser(value));
}

Profile withConfigDefaults(Profile profile, const Profile &defaults)
{
    const QString file = joinPath(profile.config, QString::fromLatin1(kConfigFileName));
    std::optional<QHash<QString, QString>> settings;
    std::error_code ec;
    if ((profile.data.isEmpty() || profile.state.isEmpty() || profile.cache.isEmpty())
        && std::filesystem::exists(std::filesystem::path(file.toStdString()), ec)) {
        settings = readIniFile(file);
    }
    const auto fill = [&settings](QString &dir, bool &usesConfig, bool &isExplicit, const QString &fallback, const QString &key) {
        if (!dir.isEmpty()) return;
        usesConfig = true;
        const QString configured = settings ? settings->value(key).trimmed() : QString();
        if (!configured.isEmpty()) {
            isExplicit = true;
            dir = cleanAbsolutePath(expandUser(configured));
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

QString profileDir(const Profile &profile, const QString &dir, const char *category, bool usesConfig,
                   bool explicitOverride, bool create, QString *error)
{
    if (usesConfig) ensure(profile, profile.config, "config", profile.configExplicit, create, nullptr);
    return ensure(profile, dir, category, explicitOverride, create, error);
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
    const QString file = joinPath(configDirectory(root, defaults.config).path, QString::fromLatin1(kConfigFileName));
    const auto settings = readIniFile(file);
    return settingPath(&settings, QStringLiteral("paths/data"), defaults.data);
}

QString dataDir(const Profile &profile, bool create, QString *error)
{
    return profileDir(profile, profile.data, "data", profile.dataUsesConfig, profile.dataExplicit, create, error);
}

QString stateDir(const Profile &profile, bool create, QString *error)
{
    return profileDir(profile, profile.state, "state", profile.stateUsesConfig, profile.stateExplicit, create, error);
}

QString cacheDir(const Profile &profile, bool create, QString *error)
{
    return profileDir(profile, profile.cache, "cache", profile.cacheUsesConfig, profile.cacheExplicit, create, error);
}

QString configDir(const Profile &profile, bool create, QString *error)
{
    return ensure(profile, profile.config, "config", profile.configExplicit, create, error);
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
    return configDir(processProfile ? *processProfile : resolveProfile(), true);
}

void writeDefaultConfigIfMissing(const Profile &profile)
{
    const QString path = joinPath(configDir(profile, true), QString::fromLatin1(kConfigFileName));
    std::error_code ec;
    const std::filesystem::path fsPath(path.toStdString());
    if (std::filesystem::exists(fsPath, ec)) {
        return;
    }
    std::ofstream file(fsPath);
    if (!file.is_open()) {
        return;
    }
    // A fully-commented template: it has no effect until a user uncomments a key.
    // CLI flags and environment variables always override these values.
    file <<
        "# muzaiten configuration (INI). Values here are used only when the matching\n"
        "# CLI flag or environment variable is not set; flags and env vars win.\n"
        "\n"
        "[paths]\n"
        "# Library database (default: $XDG_DATA_HOME/muzaiten or ~/.local/share/muzaiten).\n"
        "#data = ~/Music/muzaiten\n"
        "# UI preferences + session state (default: $XDG_STATE_HOME/muzaiten or ~/.local/state/muzaiten).\n"
        "#state = ~/.local/state/muzaiten\n"
        "# Artwork cache (default: $XDG_CACHE_HOME/muzaiten or ~/.cache/muzaiten).\n"
        "#cache = ~/.cache/muzaiten\n";
}

} // namespace AppPaths
