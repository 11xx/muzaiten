#pragma once

#include "app/AppPaths.h"

#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>

namespace StorePaths {

class Refusal final : public std::runtime_error {
public:
    Refusal(std::string path, std::string message);
    const std::string path;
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

std::filesystem::path absolute(std::string_view path);
std::filesystem::path resolvedPath(std::string_view path);
bool within(const std::filesystem::path &path, const std::filesystem::path &root);
// The private area below a data directory in which an automatic upgrade works.
// Being inside the profile keeps its last rename on one filesystem.
std::filesystem::path upgradeArea(std::string_view dataDirectory);
// Lets this thread use the two staging roots of one upgrade inside its
// workspace. No other isolated profile may lie in an ordinary data directory.
class UpgradeStaging {
public:
    UpgradeStaging(const std::filesystem::path &workspace, std::string preparation);
    ~UpgradeStaging();
    UpgradeStaging(const UpgradeStaging &) = delete;
    UpgradeStaging &operator=(const UpgradeStaging &) = delete;
    static bool admits(const std::filesystem::path &root);

private:
    const std::filesystem::path workspace;
    const std::string preparation;
    const UpgradeStaging *const outer;
};
std::filesystem::path ordinaryDataRoot(const AppPaths::Profile &profile);
std::filesystem::path isolatedRoot(const AppPaths::Profile &profile);
std::filesystem::path contained(std::string_view path, const std::filesystem::path &root);
std::optional<struct stat> privateFile(const std::filesystem::path &path);
bool statUnchanged(const struct stat &before, const struct stat &after);
bool copyStoreFileToScratch(const std::filesystem::path &source, const struct stat &expectedStat,
    const std::filesystem::path &destination);
void checkDatabase(std::string_view path, const std::filesystem::path &root, bool noAliases = false);
LibraryRootsLock lockLibraryRoots(const std::filesystem::path &libraryDatabasePath);

}
