#pragma once

#include "app/StartupStorage.h"
#include "app/StoreGeneration.h"

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>

namespace LegacySource {

enum class Store { Library, Playlists, History, State };
std::unordered_map<std::string, std::string> readOriginalScrobbleSettings(
    const std::string &library, const std::string &scratchParent, const std::string &cachePath = {});

struct CaptureOptions {
    std::string scratchParent;
    std::function<bool()> stopped;
    bool retainOwners = false;
};

class Capture {
public:
    ~Capture();
    std::string path(Store store) const;
    const muzaiten::native::Json &preview() const;
    const std::string &originIdentity() const;
    void recheck() const;

private:
    friend std::unique_ptr<Capture> capture(const StoreGeneration &, const CaptureOptions &);
    Capture();
    struct Data;
    std::unique_ptr<Data> m_data;
};

std::unique_ptr<Capture> capture(const StoreGeneration &generation, const CaptureOptions &options = {});
void inspectForStartup(Store store, const std::string &path, const std::string &scratchParent, bool legacyStores = true);
void withPairSeal(const std::string &core, const std::string &history, const CaptureOptions &options,
    const std::function<void(const std::string &)> &use);

} // namespace LegacySource
