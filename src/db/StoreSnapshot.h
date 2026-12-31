#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <span>
#include <string>

// Copies several live SQLite stores as one consistent cut.
//
// A write that spans stores commits them one after another, so copying each
// store on its own can catch the library after a change and the history before
// it. Here every store's write lock is held at once, a read transaction is
// pinned on each, and the write locks are released before any page is copied.
// Writers wait only while the read transactions are pinned.
//
// Give the stores in the order in which writers lock them (library, playlists,
// history, delivery, settings). The same order on both sides rules out a
// deadlock.
namespace StoreSnapshot {

struct Copy {
    std::filesystem::path source;
    // Created by the copy. An existing file is refused.
    std::filesystem::path destination;
};

struct Options {
    int busyTimeoutMs = 10000;
    std::function<bool()> cancelled;
};

struct Result {
    // Time from the first write lock to the release of the last one.
    std::chrono::microseconds writersHeld{0};
    std::uint64_t bytes = 0;
};

// Every copy is a single file without companions that passed quick_check and
// was synced. After an error the destinations created so far are removed.
std::expected<Result, std::string> copyTogether(std::span<const Copy> copies, const Options &options = {});

// Opens a closed copy and runs quick_check.
std::expected<void, std::string> check(const std::filesystem::path &file);

} // namespace StoreSnapshot
