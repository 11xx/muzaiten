// Observe occurrence-id equality in the runtime process, including work outside queue restoration.
#include <sqlite3.h>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <dlfcn.h>
#include <string_view>
#include <unistd.h>

namespace {
std::atomic<unsigned long long> comparisons{}, sourceScans{}, observationPrepares{}, prepares{};

using MemcmpFn = int (*)(const void *, const void *, std::size_t);
std::atomic<MemcmpFn> realMemcmp{nullptr};

__attribute__((optimize("no-tree-loop-distribute-patterns")))
bool startsWithOccurrence(const unsigned char *p, std::size_t n) noexcept
{
    static constexpr unsigned char kPrefix[11] = {
        'o', 'c', 'c', 'u', 'r', 'r', 'e', 'n', 'c', 'e', '_'
    };
    if (n < sizeof(kPrefix)) return false;
    for (std::size_t i = 0; i < sizeof(kPrefix); ++i) {
        if (p[i] != kPrefix[i]) return false;
    }
    return true;
}

__attribute__((optimize("no-tree-loop-distribute-patterns")))
int fallbackMemcmp(const unsigned char *a, const unsigned char *b, std::size_t n) noexcept
{
    for (std::size_t i = 0; i < n; ++i) {
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    }
    return 0;
}

__attribute__((constructor)) void initInterposers()
{
    realMemcmp.store(reinterpret_cast<MemcmpFn>(dlsym(RTLD_NEXT, "memcmp")), std::memory_order_release);
}
} // namespace

extern "C" int memcmp(const void *lhs, const void *rhs, std::size_t n)
{
    const auto *a = static_cast<const unsigned char *>(lhs);
    const auto *b = static_cast<const unsigned char *>(rhs);
    if (n >= 11 && startsWithOccurrence(a, n) && startsWithOccurrence(b, n))
        comparisons.fetch_add(1, std::memory_order_relaxed);
    if (const auto fn = realMemcmp.load(std::memory_order_acquire))
        return fn(lhs, rhs, n);
    return fallbackMemcmp(a, b, n);
}

extern "C" int bcmp(const void *lhs, const void *rhs, std::size_t n)
{
    return memcmp(lhs, rhs, n);
}

extern "C" int sqlite3_prepare_v2(sqlite3 *db, const char *sql, int size, sqlite3_stmt **result, const char **tail)
{
    static const auto prepare = reinterpret_cast<decltype(&sqlite3_prepare_v2)>(dlsym(RTLD_NEXT, "sqlite3_prepare_v2"));
    const std::string_view query(sql, size < 0 ? std::char_traits<char>::length(sql) : static_cast<size_t>(size));
    ++prepares;
    if (query.starts_with("SELECT canonical,body FROM ops_source_group")) ++sourceScans;
    if (query.starts_with("SELECT public_id FROM ops_observation_identity")) ++observationPrepares;
    return prepare(db, sql, size, result, tail);
}

__attribute__((destructor)) static void reportComparisons()
{
    std::fprintf(stdout, "boot-sql %d %llu %llu %llu\n", getpid(), prepares.load(), sourceScans.load(), observationPrepares.load());
    std::fprintf(stdout, "boot-comparisons %d %llu\n", getpid(), comparisons.load(std::memory_order_relaxed));
}
