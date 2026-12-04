// Observe QString equality in the desktop process, including work outside queue restoration.
#include <QStringView>
#include <sqlite3.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <string_view>
#include <unistd.h>

namespace {
std::atomic<unsigned long long> comparisons{}, sourceScans{}, observationPrepares{}, prepares{};

using EqualStrings = bool (*)(QStringView, QStringView) noexcept;
EqualStrings qtEquality()
{
    Dl_info symbol{};
    const auto interposed = static_cast<EqualStrings>(&QtPrivate::equalStrings);
    if (!dladdr(reinterpret_cast<const void *>(interposed), &symbol) || !symbol.dli_sname) std::abort();
    const auto next = reinterpret_cast<EqualStrings>(dlsym(RTLD_NEXT, symbol.dli_sname));
    if (!next) std::abort();
    return next;
}
}

bool QtPrivate::equalStrings(QStringView left, QStringView right) noexcept
{
    static const auto equal = qtEquality();
    if (std::u16string_view(left).starts_with(u"occurrence_") && std::u16string_view(right).starts_with(u"occurrence_"))
        comparisons.fetch_add(1, std::memory_order_relaxed);
    return equal(left, right);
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
