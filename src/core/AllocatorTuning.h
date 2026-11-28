#pragma once

#include <string_view>

namespace muzaiten::AllocatorTuning {

// Configures the active process memory allocator for low resident memory across
// multi-threaded Qt and SQLite workloads. Safe to call once early in main().
void configureProcess() noexcept;

// Prompts the active allocator to purge unused free pages back to the OS.
void reclaimUnusedMemory() noexcept;

// Returns "mimalloc", "jemalloc", or "system".
std::string_view activeAllocatorName() noexcept;

} // namespace muzaiten::AllocatorTuning
