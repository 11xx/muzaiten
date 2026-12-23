#pragma once

#include <string>
#include <utility>

// A legacy adapter's file, selected before dispatch to the thread that opens it.
class StoreFile final {
public:
    StoreFile() = default;
    bool isEmpty() const { return m_path.empty(); }
    const std::string &path() const & { return m_path; }
    std::string path() && { return std::move(m_path); }

private:
    friend class StoreGeneration;
    friend class StoreFixtureFile;
    explicit StoreFile(std::string path) : m_path(std::move(path)) {}
    std::string m_path;
};
