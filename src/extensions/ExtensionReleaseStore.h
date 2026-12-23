#pragma once

#include "native/EventLoop.h"
#include "native/Json.h"

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

class ExtensionReleaseStore {
public:
    explicit ExtensionReleaseStore(std::string root);
    ~ExtensionReleaseStore();
    const muzaiten::native::Json &records() const { return m_records; }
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
    muzaiten::native::Json m_records = muzaiten::native::Json::object();
    std::vector<std::string> m_unreadable;
    std::vector<std::shared_ptr<std::atomic<bool>>> m_workerCancels;
};
