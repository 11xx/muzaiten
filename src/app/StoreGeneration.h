#pragma once

#include "app/AppPaths.h"
#include "app/StoreFile.h"
#include "app/StorePathChecks.h"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::domain { class CorePath; class HistoryPath; }

class StoreGeneration;

namespace LegacySource {

// Native owners take a shared lease before opening stores. A source cut
// excludes those owners and takes SQLite's file locks as well.
class ProfileLease {
public:
    ProfileLease(const StoreGeneration &generation, bool create);
    ~ProfileLease();
    ProfileLease(const ProfileLease &) = delete;
    ProfileLease &operator=(const ProfileLease &) = delete;

private:
    int m_fd = -1;
};

} // namespace LegacySource

// File handles and checked domain paths carry the selection across
// threads; the adapters still open their connections on the calling thread.
class StoreGeneration final {
public:
    using Refusal = StorePaths::Refusal;

    // Call at the executable's profile boundary, after parsing path overrides
    // and before any I/O. Both success and refusal are fixed for the process.
    enum class DomainSelection { Enabled, Unavailable, LegacyBridge };
    static StoreGeneration process(const std::vector<std::string> &explicitStorePaths = {},
                                   DomainSelection domain = DomainSelection::Enabled);

    // MUZAITEN_STORE_GENERATION=core asks for a Core library. When the profile
    // holds no library at all, this creates an empty one for the next select().
    // Only a start of the player calls it. Starts at the same time wait for the
    // one that creates. Throws, with the found path, when anything in the
    // profile could be a library or cannot be read. Under every request it lets
    // SQLite finish the settings, state and delivery files of a new library
    // whose first player start was stopped.
    static void createIfRequested();
    // Whether this process asks for a Core library.
    static bool coreRequested();
    // Refuses, before anything is written, a profile that a start with Core may
    // not touch or cannot read.
    static void checkCoreStart(const AppPaths::Profile &profile);
    // Whether no library is selected and one of the four original databases is
    // present. A new library uses two of their names, so this identifies none.
    static bool holdsOlderStores(const AppPaths::Profile &profile);
    // Whether an explicit legacy request would open an older library that is
    // certain to be one, whatever else is selected or left in the profile.
    static bool olderLibraryOpens(const AppPaths::Profile &profile);

    // In-process fixtures with independently managed profiles.
    static StoreGeneration select();
    // The four original databases of a profile, whatever it has selected. Takes no lease.
    static StoreGeneration originals(AppPaths::Profile profile) { return StoreGeneration(std::move(profile)); }
    void checkIsolatedProfile() const;
    void checkAdoptionProfile() const;
    // An active adoption opens only in place: its home path, inodes and old
    // databases are compared at every start. A settled one is known by the
    // identity stored in the pair, wherever the profile lives and whatever
    // became of the old databases. Both throw when the adoption, rollback or
    // selection is damaged. An unusable settled receipt counts as absent.
    enum class LegacyAdoption { None, Interrupted, Active, Settled, RolledBack };
    static LegacyAdoption legacyAdoption(const AppPaths::Profile &profile);
    // Records an active adoption as settled. The caller owns the profile lock
    // and has checked the kept scrobbler sign-ins against the old library.
    // Returns whether the adoption is settled afterwards, and throws when an
    // active one cannot be.
    static bool settleLegacyAdoption(const AppPaths::Profile &profile);
    static bool interruptedLegacyAdoption(const AppPaths::Profile &profile);
    static std::string legacyAdoptionAnchor(const AppPaths::Profile &profile, std::string_view generation);
    static AppPaths::Profile bridgeRuntimeProfile(const AppPaths::Profile &profile, std::string_view anchor);
    std::optional<AppPaths::Profile> legacyContinuityProfile() const;
    std::string legacySourceIdentity() const;
    bool matchesLegacySourceIdentity(std::string_view expected) const;

    std::shared_ptr<const muzaiten::domain::CorePath> selectedCore() const;
    std::shared_ptr<const muzaiten::domain::HistoryPath> selectedHistory() const { return m_selected; }

    StoreFile library(bool create = true) const;
    StoreFile playlists(bool create = true) const;
    StoreFile history(bool create = true) const;
    StoreFile settings(bool create = true) const;
    StoreFile scrobbleDelivery() const;
    // Standalone tools can open database inputs explicitly named on their CLI.
    StoreFile inputFile(std::string path) const { return StoreFile(std::move(path)); }
    std::string features(bool create = true) const;
    // Analysis writes its tables into the file it is given, so a path that
    // names another store of this profile or one of the command's inputs is refused.
    void checkFeaturesFile(const std::string &path, const std::vector<std::string> &inputs = {}) const;
    std::string artwork(bool create = true) const;
    const AppPaths::Profile &profile() const { return m_profile; }
    const AppPaths::Profile &runtimeProfile() const { return m_bridgeRuntime ? *m_bridgeRuntime : m_profile; }
    bool legacyBridge() const { return m_bridgeRuntime.has_value(); }

private:
    static StoreGeneration select(const std::vector<std::string> &explicitStorePaths, DomainSelection domain);
    explicit StoreGeneration(AppPaths::Profile profile) : m_profile(std::move(profile)) {}
    AppPaths::Profile m_profile;
    std::optional<AppPaths::Profile> m_bridgeRuntime;
    std::shared_ptr<const muzaiten::domain::HistoryPath> m_selected;
    std::shared_ptr<LegacySource::ProfileLease> m_selectorLease;
};
