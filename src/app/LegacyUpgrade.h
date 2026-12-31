#pragma once

#include "app/AppPaths.h"
#include "app/LegacySource.h"
#include "domain/LegacyPreparation.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Takes a profile from the four original databases to a selected Core and
// History pair in one step that needs no answers. The originals are read under
// exclusive locks and stay as they are. A store the profile never had is
// created empty first, as the player does when it opens the profile.
//
// The work happens in <data>/legacy-upgrade. Publishing the selection is the
// one act that changes which library opens: before it the original databases
// are in use, after it the pair is. An interrupted run is started again, or
// finished once the switch had begun, by the next call.
namespace LegacyUpgrade {

enum class Phase {
    Check,   // Schemas, space and earlier results. No total.
    Copy,    // Bytes of the original databases.
    Migrate, // Older schemas on the private copy. No total.
    Convert, // Rows of the original databases.
    Write,   // Records of the new pair.
    Verify,  // Integrity and the comparison of both sides. No total.
    Switch,  // Settings, waiting deliveries and the selection. No total.
    Clean,   // Working files. No total.
};
std::string_view phaseName(Phase phase);

enum class Status {
    Upgraded,
    AlreadyOnCore,     // With the reason not-checked when the pair could not be opened for a look.
    NothingToUpgrade,
    StaysOnOldStorage, // By the listener's choice.
    Refused,           // Nothing was changed. The condition is looked at again next time.
    Stopped,
    Failed,            // Recorded. Tried again on request or by another application version.
    Ready,             // Only from a check: an upgrade would start.
};
std::string_view statusName(Status status);

struct Options {
    AppPaths::Profile profile;
    // Report what a run would do, without writing below the data and state directories.
    bool checkOnly = false;
    // A listener asked for it: tries again after a recorded failure and after a choice for the old storage.
    bool requested = false;
    // The caller owns the profile's instance lock for the whole call. The
    // caller must not hold a StoreGeneration opened for library use.
    bool instanceOwned = false;
    std::function<void(Phase phase, std::uint64_t done, std::uint64_t total)> progress = {};
    std::function<bool()> stopped = {};
};

struct StoreState {
    std::string name;
    bool present = false;
    int version = 0;
    int newest = 0;
    std::int64_t bytes = 0;
};

struct Count {
    std::string_view name;
    std::int64_t original = 0;
    std::int64_t converted = 0;
    std::string missing = {}; // The first setting that is lost or differs.
};

struct Outcome {
    Status status = Status::Failed;
    // A stable word for the reason of a refusal or failure, and the sentence for a listener.
    std::string reason, detail;
    std::vector<StoreState> stores;
    std::vector<std::string> absentFolders; // Enabled library folders whose rating tags could not be read.
    std::vector<std::string> leftAlone; // Paths in the upgrade area that are not the upgrade's own.
    std::uint64_t spaceNeeded = 0, spaceAvailable = 0;
    std::vector<Count> counts;
    // The adoption that a later command names.
    std::string generation, operation, sourceDigest, preparationDigest;

    muzaiten::native::Json json() const;
};

// Usable from any thread. Two calls for one profile exclude each other.
Outcome run(const Options &options);

// Remembers that the listener wants the old storage: run() leaves the profile
// alone until it is requested. Returns false when it cannot be stored.
bool recordOldStorageChoice(const AppPaths::Profile &profile);

// Remembers that the listener has read why the library was not upgraded. The
// same reason is then not shown again by this application version.
bool recordDismissal(const AppPaths::Profile &profile, const std::string &reason);
bool dismissed(const AppPaths::Profile &profile, const std::string &reason);

// The private workspace of the adoption. Its lineage registry and the
// preparation receipt remain after an upgrade.
std::filesystem::path workspace(const AppPaths::Profile &profile);

// The first count in which both sides differ.
const Count *firstDifference(const std::vector<Count> &counts);

// Steps shared with the reviewed commands.
muzaiten::domain::LegacyPairFence pairFence(const LegacySource::CaptureOptions &options);
void initializeRuntime(const LegacySource::Capture &source, const muzaiten::domain::LegacyPreparation &command,
    const AppPaths::Profile &runtime, bool ordinaryInstallation, const LegacySource::CaptureOptions &options);

} // namespace LegacyUpgrade
