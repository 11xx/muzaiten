#pragma once

#include "app/StartupStorage.h"
#include "app/StoreGeneration.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace LegacySource {

enum class Store { Library, Playlists, History, State };
std::unordered_map<std::string, std::string> readOriginalScrobbleSettings(
    const std::string &library, const std::string &scratchParent, const std::string &cachePath = {});
// A settled adoption keeps these settings beside its delivery ledger. The old
// library is read only when that copy is lost, and may be absent then.
std::unordered_map<std::string, std::string> readSettledScrobbleSettings(
    const std::string &library, const std::string &scratchParent, const std::string &cachePath);
// Settles an active adoption, keeping what the pair still reads from the old
// databases. The caller owns the profile lock. Throws when it cannot.
void settleAdoption(const StoreGeneration &generation);
// Whether the copy that a settled adoption reads holds exactly the scrobbler
// sign-ins of the old library. False as well when either cannot be read.
bool keepsScrobbleSettings(const StoreGeneration &generation);

// The reason given for a store that another program holds open.
inline constexpr std::string_view storeInUse = "An active SQLite connection owns the source";
// The reason given when the private copy does not fit.
inline constexpr std::string_view spaceMissing = "Insufficient free space for the private SQLite copies";

struct CaptureOptions {
    std::string scratchParent;
    std::function<bool()> stopped;
    bool retainOwners = false;
    // The scratch directory is the private upgrade workspace inside the data directory.
    bool scratchInProfile = false;
    // Bring the private copy of an older schema to the version this build writes.
    bool migrateCopies = false;
    // Create a store that is absent, empty, as the player does when it opens the profile.
    bool createMissing = false;
    // The caller owns the profile's instance lock for the whole call.
    bool instanceOwned = false;
    // Units handled since the previous call: copied bytes, then converted source rows.
    std::function<void(std::uint64_t)> advanced = {};
};

// What one original database holds, read without changing or copying the profile.
struct StoreSurvey {
    Store store = Store::Library;
    std::string path;
    bool present = false;
    std::int64_t bytes = 0;
    int version = 0; // 0 for a database that is absent.
    std::int64_t rows = 0; // Rows that conversion carries one by one.
    std::int64_t deliveries = 0; // Upper bound of the scrobbles sent and waiting, from the history.
    std::vector<std::string> folders = {}; // Enabled library folders, from the library.
};
std::string_view storeName(Store store);
// The newest schema this build reads for the store.
int newestVersion(Store store);
// Throws the refusals of capture() for a busy, unsafe or damaged store. Older
// and newer schemas are reported by version instead. scratchParent receives a
// private copy only of a database whose WAL holds uncheckpointed changes.
std::vector<StoreSurvey> survey(const StoreGeneration &generation, const CaptureOptions &options);

class Capture {
public:
    ~Capture();
    std::string path(Store store) const;
    const muzaiten::native::Json &preview() const;
    const std::string &originIdentity() const;
    void recheck() const;
    // Keeps the library's scrobbler sign-ins at this path for a settled pair.
    // Returns whether the file now holds those of this cut.
    bool keepScrobbleSettings(const std::string &scratchParent, const std::string &cachePath) const;

private:
    friend std::unique_ptr<Capture> capture(const StoreGeneration &, const CaptureOptions &);
    Capture();
    struct Data;
    std::unique_ptr<Data> m_data;
};

std::unique_ptr<Capture> capture(const StoreGeneration &generation, const CaptureOptions &options = {});
// Removes the private copies that an interrupted capture left below this
// scratch directory. Refuses anything without the capture's own marker.
void removeScratch(const std::string &scratchParent);
void inspectForStartup(Store store, const std::string &path, const std::string &scratchParent, bool legacyStores = true);
// Names the old databases whose contents differ from the adopted cut.
std::string changedSinceAdoption(const StoreGeneration &generation, const Capture &source);
void withPairSeal(const std::string &core, const std::string &history, const CaptureOptions &options,
    const std::function<void(const std::string &)> &use);

} // namespace LegacySource
