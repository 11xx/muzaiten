#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <vector>

namespace muzaiten::native {

// Creates path and any missing parent directories.
[[nodiscard]] std::expected<void, std::string> ensureDir(
    const std::filesystem::path &path,
    mode_t mode = 0755);

// Creates path (and missing parents) and enforces mode 0700 on the leaf
// directory. Rejects symlinks and non-directories.
[[nodiscard]] std::expected<void, std::string> ensurePrivateDir(
    const std::filesystem::path &path);

// Fsyncs a directory descriptor (ignores EINVAL/EROFS for filesystems without
// directory fsync support).
[[nodiscard]] std::expected<void, std::string> fsyncDir(
    const std::filesystem::path &dirPath);

// Atomically writes bytes to path via a sibling temp file, fsync(file),
// rename(tmp, path), and fsyncDir(parent).
[[nodiscard]] std::expected<void, std::string> atomicWriteFile(
    const std::filesystem::path &path,
    std::span<const uint8_t> bytes,
    mode_t mode = 0644);

[[nodiscard]] std::expected<void, std::string> atomicWriteFile(
    const std::filesystem::path &path,
    std::string_view text,
    mode_t mode = 0644);

// Reads a file up to maxBytes. Fails if the file exceeds maxBytes or is a directory.
[[nodiscard]] std::expected<std::vector<uint8_t>, std::string> readFile(
    const std::filesystem::path &path,
    size_t maxBytes = 64 * 1024 * 1024);

[[nodiscard]] std::expected<std::string, std::string> readFileText(
    const std::filesystem::path &path,
    size_t maxBytes = 64 * 1024 * 1024);

// XDG Base Directory Specification paths. Relative XDG_* env values are ignored.
[[nodiscard]] std::filesystem::path xdgConfigHome();
[[nodiscard]] std::filesystem::path xdgDataHome();
[[nodiscard]] std::filesystem::path xdgCacheHome();
[[nodiscard]] std::filesystem::path xdgStateHome();
[[nodiscard]] std::filesystem::path xdgRuntimeDir();

} // namespace muzaiten::native
