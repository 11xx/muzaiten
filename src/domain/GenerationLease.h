#pragma once

#include <filesystem>
#include <memory>

namespace muzaiten::domain {
class CorePath;

namespace detail {

class GenerationLease {
public:
    static std::shared_ptr<GenerationLease> acquire(const CorePath &path, bool initialize);
    static bool isLocked(const CorePath &path);
    ~GenerationLease();
    bool covers(const CorePath &path) const;
    void publishReaders();

private:
    explicit GenerationLease(std::filesystem::path generation) : directory(std::move(generation)) {}
    std::filesystem::path directory;
    bool registered = false;
    int fd = -1;
};

// A mapping opened before a local owner can prevent that owner's writes.
// Independent processes have separate SQLite mapping lifetimes.
class LocalSnapshot {
public:
    explicit LocalSnapshot(const CorePath &path);
    ~LocalSnapshot();
    LocalSnapshot(const LocalSnapshot &) = delete;
    LocalSnapshot &operator=(const LocalSnapshot &) = delete;

private:
    std::filesystem::path directory;
};

}
}
