#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace muzaiten::helper_paths {

struct ResolveOptions {
    // Explicit absolute or slash-containing override supplied by the caller.
    // When non-empty, discovery does not fall back to other locations.
    std::string_view explicitOverride{};
    // Optional environment variable checked before relative and install paths.
    const char *envVar = nullptr;
    // Optional override for the current executable path (used by unit tests).
    std::filesystem::path selfExecutableOverride{};
    // Optional override for the configured libexec/muzaiten directory (used by unit tests).
    std::filesystem::path installLibexecDirOverride{};
    // Optional PATH search after explicit, relative, and configured install paths.
    // Must remain false for security-sensitive helpers such as muzaiten-artwork-signer.
    bool allowPathFallback = false;
};

// Returns true when path refers to an existing executable regular file (following symlinks).
bool isExecutableRegularFile(const std::filesystem::path &path) noexcept;

// Returns true when path refers to an existing readable regular file (following symlinks).
bool isReadableRegularFile(const std::filesystem::path &path) noexcept;

// Resolves a helper executable by basename without dereferencing a final helper symlink,
// preserving multicall argv[0] names such as muzaiten-runtime -> ../../bin/muzaiten.
// Returns an empty string if no executable match is found.
std::string resolveHelperExecutable(std::string_view helperName, const ResolveOptions &options = {});

// Resolves a loadable helper shared module (e.g. libmuzaiten-audio-verify.so) by filename.
// Checks explicit/env overrides (failing closed without fallback when set), then the
// executable directory and marked CMake build-tree ancestors (so build-tree binaries and
// tests win over installed copies without escaping into untrusted directories), then
// sibling and configured libexec/muzaiten directories. Never searches PATH.
std::string resolveHelperModule(std::string_view moduleFileName, const ResolveOptions &options = {});

} // namespace muzaiten::helper_paths
