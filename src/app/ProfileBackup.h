#pragma once

#include "app/StoreGeneration.h"
#include "native/JsonFwd.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

// A backup of a profile on the older storage: the library, playlists, history
// and settings stores as one cut, with the configuration and window files.
//
// A backup is a private directory that is complete once it has its final name.
// Its manifest lists every file with size and SHA-256. The player can keep
// running while one is made. A selected Core pair has recovery checkpoints
// instead and is refused here.
namespace ProfileBackup {

struct Created {
    std::filesystem::path folder;
    std::chrono::microseconds writersHeld{0};
    std::uint64_t bytes = 0;
    // Sign-ins that an older version left in the settings.
    bool containsSignIns = false;
};

struct Restored {
    std::string createdAt;
    std::size_t files = 0;
    // Listens that had not been delivered when the backup was made.
    std::int64_t waitingListens = 0;
};

// Every way a backup can hold less than the listener may expect.
const std::vector<std::string> &notIncluded();

std::expected<Created, std::string> create(const StoreGeneration &generation, const std::filesystem::path &parent,
    const std::function<bool()> &cancelled = {});

// Reads every file again. Returns the manifest.
std::expected<muzaiten::native::Json, std::string> verify(const std::filesystem::path &folder);

// Restores into a profile that has none of the files yet. A file with the
// expected content counts as restored, so an interrupted restore can be run
// again. Nothing that exists is replaced. Sending listens starts switched off,
// because the services may already have some of the ones that wait here.
std::expected<Restored, std::string> restore(const std::filesystem::path &folder, const AppPaths::Profile &profile);

} // namespace ProfileBackup
