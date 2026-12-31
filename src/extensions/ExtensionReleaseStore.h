#pragma once

#include "native/EventLoop.h"
#include "native/JsonFwd.h"

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

class ExtensionReleaseStore {
public:
    explicit ExtensionReleaseStore(std::string root);
    ~ExtensionReleaseStore();
    // The managed folder with links in its own path resolved.
    const std::string &root() const { return m_root; }
    const muzaiten::native::Json &records() const;
    std::vector<std::string> directories() const;
    std::string manifest(const std::string &id, const muzaiten::native::Json &record) const;
    static std::string manifestInRoot(const std::string &root, const std::string &id, const muzaiten::native::Json &record);
    bool verifyManagedFiles(const std::string &id, const muzaiten::native::Json &record) const;
    static bool verifyManagedFilesInRoot(const std::string &root, const std::string &id, const muzaiten::native::Json &record);
    bool save(const std::string &id, const muzaiten::native::Json &record);
    void cancelDownload();
    void prepare(muzaiten::native::AliveToken owner, std::string operation, const muzaiten::native::Json &choices,
                 const std::vector<std::string> &local, std::function<void(muzaiten::native::Json)> done);
private:
    std::string m_root;
    std::unique_ptr<muzaiten::native::Json> m_records;
    std::vector<std::string> m_unreadable;
    std::vector<std::shared_ptr<std::atomic<bool>>> m_workerCancels;
};
