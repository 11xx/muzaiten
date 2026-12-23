#pragma once

#include "native/JsonFwd.h"

#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

class FeatureStore;
class StoreGeneration;

namespace StartupStorage {

struct Issue {
    std::string store;
    std::string path;
    std::string error;
    bool required = true;
};

struct Report {
    std::vector<Issue> issues;
    std::string phase = "preflight";
    bool ok() const;
    muzaiten::native::Json json() const;
    std::string summary() const;
};

class Failure final : public std::runtime_error {
public:
    explicit Failure(Report report);
    const Report report;
};

Report inspect(const StoreGeneration &generation, bool legacyStores = true,
    std::unique_ptr<FeatureStore> *openedFeatures = nullptr);
[[noreturn]] void fail(const std::string &store, const std::string &path, const std::string &error);

} // namespace StartupStorage
