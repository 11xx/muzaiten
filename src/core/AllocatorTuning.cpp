#include "core/AllocatorTuning.h"

#if defined(MUZAITEN_HAVE_MIMALLOC)
#include <mimalloc.h>
#elif defined(MUZAITEN_HAVE_JEMALLOC)
#include <jemalloc/jemalloc.h>
#elif defined(__GLIBC__)
#include <malloc.h>
#endif

namespace muzaiten::AllocatorTuning {

void configureProcess() noexcept
{
#if defined(MUZAITEN_HAVE_MIMALLOC)
    // Promptly return decommitted segments to the OS so transient spikes from
    // scans, imports, or checkpoints do not linger as private dirty RSS.
    mi_option_set(mi_option_purge_delay, 250);
    mi_option_set(mi_option_purge_decommits, 1);
#elif defined(MUZAITEN_HAVE_JEMALLOC)
    // jemalloc manages background decay per arena; no extra runtime setup needed.
#elif defined(__GLIBC__)
    // Cap per-thread glibc arenas to prevent 64 MiB arena proliferation across
    // Qt/SQLite worker pools and return medium-sized allocations via mmap.
    mallopt(M_ARENA_MAX, 2);
    mallopt(M_MMAP_THRESHOLD, 128 * 1024);
    mallopt(M_TRIM_THRESHOLD, 128 * 1024);
#endif
}

void reclaimUnusedMemory() noexcept
{
#if defined(MUZAITEN_HAVE_MIMALLOC)
    mi_collect(true);
#elif defined(MUZAITEN_HAVE_JEMALLOC)
    (void)mallctl("arena." "4096" ".purge", nullptr, nullptr, nullptr, 0);
#elif defined(__GLIBC__)
    ::malloc_trim(0);
#endif
}

std::string_view activeAllocatorName() noexcept
{
#if defined(MUZAITEN_HAVE_MIMALLOC)
    return "mimalloc";
#elif defined(MUZAITEN_HAVE_JEMALLOC)
    return "jemalloc";
#else
    return "system";
#endif
}

} // namespace muzaiten::AllocatorTuning
