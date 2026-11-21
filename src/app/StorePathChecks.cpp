#include "app/StorePathChecks.h"

#include <QDir>
#include <QFile>

#include <algorithm>
#include <cerrno>
#include <unistd.h>

namespace StorePaths {
namespace fs = std::filesystem;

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
            throw Refusal(path, QStringLiteral("Cannot verify an isolated store path"));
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

Refusal::Refusal(QString location, QString message)
    : std::runtime_error(message.toStdString()), path(std::move(location))
{
}

fs::path isolatedRoot(const AppPaths::Profile &profile)
{
    if (profile.root.isEmpty()) {
        throw Refusal({}, QStringLiteral("A non-legacy store generation requires an explicit isolated state root"));
    }
    const auto root = resolvedPath(profile.root);
    const auto xdg = AppPaths::xdgProfile();
    const auto ordinary = AppPaths::ordinaryProfile();
    for (const auto &path : {xdg.data, xdg.state, xdg.cache, xdg.config,
                             ordinary.data, ordinary.state, ordinary.cache}) {
        const auto target = resolvedPath(path);
        if (within(root, target) || within(target, root)) {
            throw Refusal(profile.root, QStringLiteral("The isolated state root overlaps the ordinary profile"));
        }
    }
    return root;
}

fs::path contained(const QString &path, const fs::path &root)
{
    const auto target = resolvedPath(path);
    if (!within(target, root))
        throw Refusal(path, QStringLiteral("Store path escapes the isolated state root"));
    return target;
}

namespace {

fs::path checkDatabaseFile(const QString &path, const fs::path &root, bool noAliases)
{
    const auto target = contained(path, root);
    if (noAliases && absolute(path) != target)
        throw Refusal(path, QStringLiteral("Store path uses an alias"));
    std::error_code error;
    const auto status = fs::status(target, error);
    if (error == std::errc::no_such_file_or_directory) return target;
    if (!error && fs::is_regular_file(status)) {
        const auto links = fs::hard_link_count(target, error);
        if (!error && links == 1) return target;
        if (noAliases && error == std::errc::no_such_file_or_directory) return target;
    }
    throw Refusal(path, QStringLiteral("Cannot verify an isolated store file"));
}

}

std::optional<struct stat> privateFile(const fs::path &path)
{
    struct stat info {};
    const auto name = QFile::decodeName(path.c_str());
    if (::lstat(path.c_str(), &info) != 0) {
        if (errno == ENOENT) return std::nullopt;
        throw Refusal(name, QStringLiteral("Cannot verify domain store file"));
    }
    if (!S_ISREG(info.st_mode) || info.st_uid != geteuid()
        || (info.st_mode & (S_IWGRP | S_IWOTH)) || info.st_nlink != 1)
        throw Refusal(name, QStringLiteral("Unsafe domain store file"));
    return info;
}

void checkDatabase(const QString &db, const fs::path &root, bool noAliases)
{
    const auto target = checkDatabaseFile(db, root, noAliases);
    const QString canonical = QFile::decodeName(target.c_str());
    const bool aliased = absolute(db) != target;
    for (const auto *suffix : {"-wal", "-shm", "-journal", ".lock"}) {
        const auto extension = QString::fromLatin1(suffix);
        checkDatabaseFile(db + extension, root, noAliases);
        if (aliased) checkDatabaseFile(canonical + extension, root, noAliases);
    }
}

}
