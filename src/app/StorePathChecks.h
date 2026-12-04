#pragma once

#include "app/AppPaths.h"

#include <filesystem>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <optional>
#include <sys/stat.h>

namespace StorePaths {

class Refusal final : public std::runtime_error {
public:
    Refusal(QString path, QString message);
    const QString path;
};

class LibraryRootsLock final {
public:
    LibraryRootsLock() = default;
    LibraryRootsLock(std::shared_ptr<std::recursive_mutex> mutex,
                     std::unique_lock<std::recursive_mutex> lock) noexcept
        : m_mutex(std::move(mutex)), m_lock(std::move(lock)) {}
    LibraryRootsLock(LibraryRootsLock &&) noexcept = default;
    LibraryRootsLock &operator=(LibraryRootsLock &&) noexcept = default;
    LibraryRootsLock(const LibraryRootsLock &) = delete;
    LibraryRootsLock &operator=(const LibraryRootsLock &) = delete;
    void unlock()
    {
        if (m_lock.owns_lock()) m_lock.unlock();
        m_mutex.reset();
    }

private:
    std::shared_ptr<std::recursive_mutex> m_mutex;
    std::unique_lock<std::recursive_mutex> m_lock;
};

std::filesystem::path absolute(const QString &path);
std::filesystem::path resolvedPath(const QString &path);
bool within(const std::filesystem::path &path, const std::filesystem::path &root);
std::filesystem::path ordinaryDataRoot(const AppPaths::Profile &profile);
std::filesystem::path isolatedRoot(const AppPaths::Profile &profile);
std::filesystem::path contained(const QString &path, const std::filesystem::path &root);
std::optional<struct stat> privateFile(const std::filesystem::path &path);
bool statUnchanged(const struct stat &before, const struct stat &after);
bool copyStoreFileToScratch(const std::filesystem::path &source, const struct stat &expectedStat,
    const std::filesystem::path &destination);
void checkDatabase(const QString &path, const std::filesystem::path &root, bool noAliases = false);
LibraryRootsLock lockLibraryRoots(const std::filesystem::path &libraryDatabasePath);

}
