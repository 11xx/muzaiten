// Observe QString equality in the desktop process, including work outside queue restoration.
#include <QStringView>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <string_view>
#include <unistd.h>

namespace {
std::atomic<unsigned long long> comparisons{};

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

__attribute__((destructor)) static void reportComparisons()
{
    std::fprintf(stdout, "boot-comparisons %d %llu\n", getpid(), comparisons.load(std::memory_order_relaxed));
}
