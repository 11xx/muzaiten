#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace LocalFileError {

using RootAvailabilityFn = std::function<bool(std::string_view)>;

// Returns true when rootPath exists, can be opened as a directory, and contains
// at least one entry other than "." and "..".
bool isLocalRootAvailable(std::string_view rootPath);

// Classifies an openat2/open errno for a local audio path against configured
// library roots. Pass a custom isRootAvailable predicate in tests to avoid
// touching the host filesystem.
std::string classifyOpenError(int err, std::string_view nativePath,
                              const std::optional<std::vector<std::string>> &enabledRoots,
                              const RootAvailabilityFn &isRootAvailable = {});

// Reason returned when a path opens but is not a readable non-empty regular file.
std::string unreadableRegularFileReason();

// Formats a plain-language playback/enqueue error message using singular or
// plural wording based on requestedCount.
std::string formatPlaybackError(std::size_t requestedCount, const std::string &reason);

// Probes a single local path with openat2(RESOLVE_NO_SYMLINKS) and returns a
// classified plain-language reason when unavailable, or an empty string if it
// opens as a readable non-empty regular file or is not a local path.
std::string probePathReason(const std::string &path,
                            const std::optional<std::vector<std::string>> &enabledRoots,
                            const RootAvailabilityFn &isRootAvailable = {});

} // namespace LocalFileError
