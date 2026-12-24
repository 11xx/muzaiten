#pragma once

#include "native/EventLoop.h"

#include <any>
#include <chrono>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <memory>
#include <optional>
#include <ranges>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace nt {

namespace detail {

struct TestFailureAbort final {
    std::string message;
    const char *file = "";
    int line = 0;
};

struct TestSkipAbort final {
    std::string reason;
    const char *file = "";
    int line = 0;
};

struct DataRow final {
    std::string name;
    std::any payload;
};

struct RegisteredCase final {
    std::string name;
    bool hasData = false;
    std::function<void()> dataFn;
    std::function<void()> runFn;
};

struct SuiteHooks final {
    std::string suiteName;
    std::function<void()> initTestCase;
    std::function<void()> cleanupTestCase;
    std::function<void()> init;
    std::function<void()> cleanup;
    std::vector<RegisteredCase> cases;
};

// Runtime context API implemented in NativeTestMain.cpp.
void pushDataRow(DataRow row);
const std::any &currentRowPayload();
std::string_view currentCaseName() noexcept;
std::string_view currentRowName() noexcept;
int executeSuite(const SuiteHooks &hooks, int argc, char **argv);
[[noreturn]] void failAt(const char *file, int line, std::string message);
[[noreturn]] void skipAt(const char *file, int line, std::string reason);
void recordFailureAt(const char *file, int line, std::string message) noexcept;
std::string describeCurrentException();

template <typename T>
concept StandardInt = std::integral<T>
    && !std::same_as<T, bool>
    && !std::same_as<T, char>
    && !std::same_as<T, char8_t>
    && !std::same_as<T, char16_t>
    && !std::same_as<T, char32_t>
    && !std::same_as<T, wchar_t>;

template <typename T>
struct NormalizeRowArg {
    using type = std::decay_t<T>;
};

template <>
struct NormalizeRowArg<const char *> {
    using type = std::string;
};

template <>
struct NormalizeRowArg<char *> {
    using type = std::string;
};

template <>
struct NormalizeRowArg<std::string_view> {
    using type = std::string;
};

template <std::size_t N>
struct NormalizeRowArg<char[N]> {
    using type = std::string;
};

template <std::size_t N>
struct NormalizeRowArg<const char[N]> {
    using type = std::string;
};

template <typename T>
using NormalizeRowArgT = typename NormalizeRowArg<std::remove_cvref_t<T>>::type;

template <typename T>
concept CStringLike = std::same_as<std::decay_t<T>, const char *>
    || std::same_as<std::decay_t<T>, char *>;

template <typename T>
concept StringLike = std::same_as<std::decay_t<T>, std::string>
    || std::same_as<std::decay_t<T>, std::string_view>;

inline bool compareCString(const char *a, const char *b) noexcept
{
    if (a == nullptr || b == nullptr) {
        return a == b;
    }
    return std::string_view(a) == std::string_view(b);
}

inline bool compareCStringToView(const char *cstr, std::string_view sv) noexcept
{
    return cstr != nullptr && std::string_view(cstr) == sv;
}

template <typename A, typename B>
bool compareEqual(const A &a, const B &b)
{
    using DA = std::decay_t<A>;
    using DB = std::decay_t<B>;
    if constexpr (StandardInt<DA> && StandardInt<DB>) {
        return std::cmp_equal(a, b);
    } else if constexpr (CStringLike<A> && CStringLike<B>) {
        return compareCString(a, b);
    } else if constexpr (CStringLike<A> && StringLike<B>) {
        return compareCStringToView(a, b);
    } else if constexpr (StringLike<A> && CStringLike<B>) {
        return compareCStringToView(b, a);
    } else if constexpr (StringLike<A> && StringLike<B>) {
        return std::string_view(a) == std::string_view(b);
    } else {
        return a == b;
    }
}

inline std::string quoteString(std::string_view sv)
{
    constexpr std::size_t kMaxChars = 512;
    std::string out;
    out.reserve(std::min(sv.size(), kMaxChars) + 2);
    out.push_back('"');
    const std::size_t limit = std::min(sv.size(), kMaxChars);
    for (std::size_t i = 0; i < limit; ++i) {
        const unsigned char c = static_cast<unsigned char>(sv[i]);
        switch (c) {
        case '\\': out.append("\\\\"); break;
        case '"': out.append("\\\""); break;
        case '\n': out.append("\\n"); break;
        case '\r': out.append("\\r"); break;
        case '\t': out.append("\\t"); break;
        default:
            if (c < 0x20 || c == 0x7f) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\x%02x", static_cast<unsigned>(c));
                out.append(buf);
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    if (sv.size() > kMaxChars) {
        out.append("...(");
        out.append(std::to_string(sv.size()));
        out.append(" bytes)");
    }
    out.push_back('"');
    return out;
}

template <typename T>
struct IsOptional : std::false_type {};

template <typename U>
struct IsOptional<std::optional<U>> : std::true_type {};

inline std::string formatCString(const char *value)
{
    return value == nullptr ? std::string("<null>") : quoteString(std::string_view(value));
}

template <typename T>
std::string formatValue(const T &value)
{
    using D = std::decay_t<T>;
    if constexpr (std::same_as<D, bool>) {
        return value ? "true" : "false";
    } else if constexpr (std::same_as<D, std::nullptr_t>) {
        return "nullptr";
    } else if constexpr (std::same_as<D, std::string> || std::same_as<D, std::string_view>) {
        return quoteString(value);
    } else if constexpr (CStringLike<T>) {
        return formatCString(value);
    } else if constexpr (std::same_as<D, std::filesystem::path>) {
        return quoteString(value.string());
    } else if constexpr (std::same_as<D, char>) {
        const unsigned char c = static_cast<unsigned char>(value);
        if (c >= 0x20 && c < 0x7f) {
            return std::string("'") + value + "'";
        }
        char buf[12];
        std::snprintf(buf, sizeof(buf), "'\\x%02x'", static_cast<unsigned>(c));
        return buf;
    } else if constexpr (std::is_enum_v<D>) {
        return "enum(" + std::to_string(std::to_underlying(value)) + ")";
    } else if constexpr (std::floating_point<D>) {
        std::ostringstream oss;
        oss << std::setprecision(15) << value;
        return oss.str();
    } else if constexpr (std::integral<D>) {
        return std::to_string(value);
    } else if constexpr (IsOptional<D>::value) {
        if (!value.has_value()) {
            return "std::nullopt";
        }
        return "optional(" + formatValue(*value) + ")";
    } else if constexpr (std::is_pointer_v<D>) {
        if (value == nullptr) {
            return "nullptr";
        }
        std::ostringstream oss;
        oss << static_cast<const void *>(value);
        return oss.str();
    } else if constexpr (requires(const D &v) { { v.dump() } -> std::convertible_to<std::string>; }) {
        return std::string(value.dump());
    } else if constexpr (std::ranges::input_range<D>) {
        std::string out = "[";
        std::size_t idx = 0;
        constexpr std::size_t kMaxElems = 16;
        for (const auto &elem : value) {
            if (idx > 0) {
                out.append(", ");
            }
            if (idx >= kMaxElems) {
                out.append("...");
                break;
            }
            out.append(formatValue(elem));
            ++idx;
        }
        out.push_back(']');
        return out;
    } else if constexpr (requires(std::ostream &os, const T &v) { os << v; }) {
        std::ostringstream oss;
        oss << value;
        return oss.str();
    } else {
        return "<unprintable>";
    }
}

template <typename A, typename B>
void verifyCompare(const A &actual, const B &expected,
    const char *actualExpr, const char *expectedExpr,
    const char *file, int line)
{
    if (!compareEqual(actual, expected)) {
        std::string msg = "Compared values are not the same\n";
        msg += "   Actual   (" + std::string(actualExpr) + "): " + formatValue(actual) + "\n";
        msg += "   Expected (" + std::string(expectedExpr) + "): " + formatValue(expected);
        failAt(file, line, std::move(msg));
    }
}

template <typename A, typename B>
void verifyCompareAfterTimeout(const A &actual, const B &expected,
    const char *actualExpr, const char *expectedExpr,
    int timeoutMs, const char *file, int line)
{
    if (!compareEqual(actual, expected)) {
        std::string msg = "Compared values are not the same after "
            + std::to_string(timeoutMs) + " ms\n";
        msg += "   Actual   (" + std::string(actualExpr) + "): " + formatValue(actual) + "\n";
        msg += "   Expected (" + std::string(expectedExpr) + "): " + formatValue(expected);
        failAt(file, line, std::move(msg));
    }
}

inline bool fuzzyEqual(double a, double b, double relTol = 1e-12, double absTol = 1e-12) noexcept
{
    if (std::isnan(a) || std::isnan(b)) {
        return false;
    }
    if (a == b) {
        return true;
    }
    const double diff = std::abs(a - b);
    return diff <= std::max(absTol, relTol * std::max(std::abs(a), std::abs(b)));
}

} // namespace detail

// Adds a named data row during a *_data() function.
template <typename... Args>
void addRow(std::string_view name, Args &&...args)
{
    using TupleType = std::tuple<detail::NormalizeRowArgT<Args>...>;
    detail::pushDataRow(detail::DataRow{
        .name = std::string(name),
        .payload = std::make_any<TupleType>(detail::NormalizeRowArgT<Args>(std::forward<Args>(args))...),
    });
}

// Fetches the current row's typed payload inside a data-driven test case.
// For 1 type, returns `const T &`; for multiple types, returns `const std::tuple<Ts...> &`.
template <typename... Args>
const auto &fetch()
{
    static_assert(sizeof...(Args) >= 1, "nt::fetch requires at least one type");
    using TupleType = std::tuple<detail::NormalizeRowArgT<Args>...>;
    const auto &payload = detail::currentRowPayload();
    const auto *typed = std::any_cast<TupleType>(&payload);
    if (typed == nullptr) {
        detail::failAt(__FILE__, __LINE__,
            "nt::fetch<...> type mismatch for row '" + std::string(detail::currentRowName()) + "'");
    }
    if constexpr (sizeof...(Args) == 1) {
        return std::get<0>(*typed);
    } else {
        return *typed;
    }
}

inline std::string_view currentCaseName() noexcept
{
    return detail::currentCaseName();
}

inline std::string_view currentRowName() noexcept
{
    return detail::currentRowName();
}

// Records a test failure without throwing. Safe to invoke from destructors
// (such as fixture teardown checks) without risking std::terminate().
inline void recordFailure(const char *file, int line, std::string message) noexcept
{
    detail::recordFailureAt(file, line, std::move(message));
}

// Pumps the current thread's native EventLoop for `ms` milliseconds using a
// monotonic clock without busy-spinning. If ms <= 0, drains immediately ready
// tasks/events up to a bounded iteration count.
inline void wait(int ms)
{
    auto &loop = muzaiten::native::EventLoop::requireCurrent();
    if (ms <= 0) {
        constexpr int kMaxDrain = 64;
        for (int i = 0; i < kMaxDrain; ++i) {
            if (!loop.runOnce(0)) {
                break;
            }
        }
        return;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            break;
        }
        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const int slice = rem > 0 ? static_cast<int>(rem) : 1;
        loop.runOnce(slice);
    }
}

// Waits until `predicate()` returns true or `timeoutMs` elapses, pumping the
// active thread's native EventLoop in between checks. EventLoop callbacks wake
// immediately; external state (child processes, files, atomics) is re-checked
// every 10 ms at most without busy-spinning.
template <typename Predicate>
[[nodiscard]] bool waitFor(Predicate &&predicate, int timeoutMs = 5000)
{
    if (predicate()) {
        return true;
    }
    auto &loop = muzaiten::native::EventLoop::requireCurrent();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, timeoutMs));
    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return static_cast<bool>(predicate());
        }
        const auto remMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const int slice = static_cast<int>(std::min<long long>(std::max<long long>(1, remMs), 10));
        loop.runOnce(slice);
        if (predicate()) {
            return true;
        }
    }
}

inline bool fuzzyCompare(double a, double b, double relTol = 1e-12, double absTol = 1e-12) noexcept
{
    return detail::fuzzyEqual(a, b, relTol, absTol);
}

namespace detail {

template <typename Expected, typename CheckFn, typename FinalFn>
void tryCompareWithTimeout(const Expected &expected, int timeoutMs,
    CheckFn &&checkFn, FinalFn &&finalFn)
{
    if (!::nt::waitFor([&]() -> bool { return checkFn(expected); }, timeoutMs)) {
        finalFn(expected);
    }
}

} // namespace detail

// Suite builder used to register cases on a SuiteClass instance.
template <typename SuiteClass>
class SuiteBuilder final {
public:
    SuiteBuilder(SuiteClass &instance, std::vector<detail::RegisteredCase> &cases) noexcept
        : instance_(instance)
        , cases_(cases)
    {
    }

    void add(std::string name, void (SuiteClass::*fn)())
    {
        cases_.push_back(detail::RegisteredCase{
            .name = std::move(name),
            .hasData = false,
            .dataFn = {},
            .runFn = [inst = &instance_, fn] { (inst->*fn)(); },
        });
    }

    void addData(std::string name, void (SuiteClass::*dataFn)(), void (SuiteClass::*fn)())
    {
        cases_.push_back(detail::RegisteredCase{
            .name = std::move(name),
            .hasData = true,
            .dataFn = [inst = &instance_, dataFn] { (inst->*dataFn)(); },
            .runFn = [inst = &instance_, fn] { (inst->*fn)(); },
        });
    }

    // Registers an inline data-driven case using typed row structs and a callable.
    template <typename Row, typename Fn>
    void addRows(std::string name, std::vector<std::pair<std::string, Row>> rows, Fn &&fn)
    {
        auto sharedRows = std::make_shared<std::vector<std::pair<std::string, Row>>>(std::move(rows));
        auto sharedFn = std::make_shared<std::decay_t<Fn>>(std::forward<Fn>(fn));
        cases_.push_back(detail::RegisteredCase{
            .name = std::move(name),
            .hasData = true,
            .dataFn = [sharedRows] {
                for (const auto &[rowName, rowVal] : *sharedRows) {
                    addRow(rowName, rowVal);
                }
            },
            .runFn = [inst = &instance_, sharedFn] {
                const auto &row = fetch<Row>();
                (*sharedFn)(*inst, row);
            },
        });
    }

private:
    SuiteClass &instance_;
    std::vector<detail::RegisteredCase> &cases_;
};

template <typename SuiteClass>
int runSuite(std::string suiteName, int argc, char **argv)
{
    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);

    SuiteClass suite{};
    detail::SuiteHooks hooks;
    hooks.suiteName = std::move(suiteName);

    if constexpr (requires(SuiteClass &s) { s.initTestCase(); }) {
        hooks.initTestCase = [&suite] { suite.initTestCase(); };
    }
    if constexpr (requires(SuiteClass &s) { s.cleanupTestCase(); }) {
        hooks.cleanupTestCase = [&suite] { suite.cleanupTestCase(); };
    }
    if constexpr (requires(SuiteClass &s) { s.init(); }) {
        hooks.init = [&suite] { suite.init(); };
    }
    if constexpr (requires(SuiteClass &s) { s.cleanup(); }) {
        hooks.cleanup = [&suite] { suite.cleanup(); };
    }

    SuiteBuilder<SuiteClass> builder(suite, hooks.cases);
    if constexpr (requires(SuiteBuilder<SuiteClass> &b) { SuiteClass::ntRegisterTests(b); }) {
        SuiteClass::ntRegisterTests(builder);
    } else if constexpr (requires(SuiteClass &s, SuiteBuilder<SuiteClass> &b) { s.registerTests(b); }) {
        suite.registerTests(builder);
    } else {
        static_assert(sizeof(SuiteClass) == 0,
            "SuiteClass must define NT_SUITE(SuiteClass) ... NT_END_SUITE() or registerTests(nt::SuiteBuilder<SuiteClass> &)");
    }

    return detail::executeSuite(hooks, argc, argv);
}

} // namespace nt

// Suite registration macros (inside the suite class body).
#define NT_SUITE(SuiteType)                                                    \
    using NtSuiteType = SuiteType;                                             \
    static void ntRegisterTests(::nt::SuiteBuilder<SuiteType> &nt_suite) {

#define NT_CASE(fn)                                                            \
        nt_suite.add(#fn, &NtSuiteType::fn);

#define NT_DATA_CASE(fn)                                                       \
        nt_suite.addData(#fn, &NtSuiteType::fn##_data, &NtSuiteType::fn);

#define NT_DATA_CASE_WITH(fn, dataFn)                                          \
        nt_suite.addData(#fn, &NtSuiteType::dataFn, &NtSuiteType::fn);

#define NT_END_SUITE()                                                         \
    }

#define NT_MAIN(SuiteClass)                                                    \
    int main(int argc, char **argv)                                            \
    {                                                                          \
        return ::nt::runSuite<SuiteClass>(#SuiteClass, argc, argv);            \
    }

// Assertion macros (single-evaluation, rich diagnostics).
#define NT_VERIFY(cond)                                                        \
    do {                                                                       \
        if (!static_cast<bool>(cond)) {                                        \
            ::nt::detail::failAt(__FILE__, __LINE__,                           \
                "'" #cond "' returned FALSE.");                                \
        }                                                                      \
    } while (false)

#define NT_VERIFY2(cond, msg)                                                  \
    do {                                                                       \
        if (!static_cast<bool>(cond)) {                                        \
            ::nt::detail::failAt(__FILE__, __LINE__,                           \
                "'" #cond "' returned FALSE. (" + std::string(msg) + ")");     \
        }                                                                      \
    } while (false)

#define NT_COMPARE(actual, expected)                                           \
    do {                                                                       \
        ::nt::detail::verifyCompare(                                           \
            (actual), (expected),                                              \
            #actual, #expected, __FILE__, __LINE__);                           \
    } while (false)

#define NT_FUZZY_COMPARE(actual, expected, tol)                                \
    do {                                                                       \
        const double nt_internal_actual = static_cast<double>(actual);         \
        const double nt_internal_expected = static_cast<double>(expected);     \
        const double nt_internal_tol = static_cast<double>(tol);               \
        if (!::nt::detail::fuzzyEqual(                                         \
                nt_internal_actual, nt_internal_expected,                      \
                nt_internal_tol, nt_internal_tol)) {                           \
            ::nt::detail::failAt(__FILE__, __LINE__,                           \
                "Fuzzy compare failed\n   Actual   (" #actual "): "            \
                    + ::nt::detail::formatValue(nt_internal_actual)            \
                    + "\n   Expected (" #expected "): "                        \
                    + ::nt::detail::formatValue(nt_internal_expected));        \
        }                                                                      \
    } while (false)

#define NT_FAIL(msg)                                                           \
    ::nt::detail::failAt(__FILE__, __LINE__, std::string(msg))

#define NT_SKIP(msg)                                                           \
    ::nt::detail::skipAt(__FILE__, __LINE__, std::string(msg))

#define NT_RECORD_FAILURE(msg)                                                 \
    ::nt::recordFailure(__FILE__, __LINE__, std::string(msg))

#define NT_VERIFY_THROWS(expr, ExceptionType)                                  \
    do {                                                                       \
        bool nt_internal_caught = false;                                       \
        try {                                                                  \
            (void)(expr);                                                      \
        } catch (const ExceptionType &) {                                      \
            nt_internal_caught = true;                                         \
        } catch (...) {                                                        \
            ::nt::detail::failAt(__FILE__, __LINE__,                           \
                "Expected '" #expr "' to throw " #ExceptionType                \
                ", but caught a different exception: "                         \
                + ::nt::detail::describeCurrentException());                   \
        }                                                                      \
        if (!nt_internal_caught) {                                             \
            ::nt::detail::failAt(__FILE__, __LINE__,                           \
                "Expected '" #expr "' to throw " #ExceptionType                \
                ", but no exception was thrown.");                             \
        }                                                                      \
    } while (false)

#define NT_VERIFY_THROWS_ANY(expr)                                             \
    do {                                                                       \
        bool nt_internal_caught = false;                                       \
        try {                                                                  \
            (void)(expr);                                                      \
        } catch (...) {                                                        \
            nt_internal_caught = true;                                         \
        }                                                                      \
        if (!nt_internal_caught) {                                             \
            ::nt::detail::failAt(__FILE__, __LINE__,                           \
                "Expected '" #expr "' to throw an exception, "                 \
                "but no exception was thrown.");                               \
        }                                                                      \
    } while (false)

#define NT_VERIFY_NO_THROW(expr)                                               \
    do {                                                                       \
        try {                                                                  \
            (void)(expr);                                                      \
        } catch (...) {                                                        \
            ::nt::detail::failAt(__FILE__, __LINE__,                           \
                "Expected '" #expr "' not to throw, but caught: "              \
                + ::nt::detail::describeCurrentException());                   \
        }                                                                      \
    } while (false)

// EventLoop-backed waits and polling assertions.
#define NT_WAIT(ms) ::nt::wait(ms)

#define NT_TRY_VERIFY_WITH_TIMEOUT(expr, timeoutMs)                            \
    do {                                                                       \
        const int nt_internal_timeout = (timeoutMs);                           \
        if (!::nt::waitFor([&]() -> bool { return static_cast<bool>(expr); },  \
                nt_internal_timeout)) {                                        \
            ::nt::detail::failAt(__FILE__, __LINE__,                           \
                "'" #expr "' returned FALSE after "                            \
                    + std::to_string(nt_internal_timeout) + " ms.");           \
        }                                                                      \
    } while (false)

#define NT_TRY_VERIFY(expr) NT_TRY_VERIFY_WITH_TIMEOUT(expr, 5000)

#define NT_TRY_VERIFY2_WITH_TIMEOUT(expr, msg, timeoutMs)                      \
    do {                                                                       \
        const int nt_internal_timeout = (timeoutMs);                           \
        if (!::nt::waitFor([&]() -> bool { return static_cast<bool>(expr); },  \
                nt_internal_timeout)) {                                        \
            ::nt::detail::failAt(__FILE__, __LINE__,                           \
                "'" #expr "' returned FALSE after "                            \
                    + std::to_string(nt_internal_timeout) + " ms. ("           \
                    + std::string(msg) + ")");                                 \
        }                                                                      \
    } while (false)

#define NT_TRY_VERIFY2(expr, msg) NT_TRY_VERIFY2_WITH_TIMEOUT(expr, msg, 5000)

#define NT_TRY_COMPARE_WITH_TIMEOUT(actual, expected, timeoutMs)               \
    do {                                                                       \
        const int nt_internal_timeout = (timeoutMs);                           \
        ::nt::detail::tryCompareWithTimeout(                                   \
            (expected), nt_internal_timeout,                                   \
            [&](const auto &nt_internal_expected) -> bool {                    \
                return ::nt::detail::compareEqual((actual),                    \
                    nt_internal_expected);                                     \
            },                                                                 \
            [&](const auto &nt_internal_expected) {                            \
                ::nt::detail::verifyCompareAfterTimeout(                       \
                    (actual), nt_internal_expected,                            \
                    #actual, #expected, nt_internal_timeout,                   \
                    __FILE__, __LINE__);                                       \
            });                                                                \
    } while (false)

#define NT_TRY_COMPARE(actual, expected)                                       \
    NT_TRY_COMPARE_WITH_TIMEOUT(actual, expected, 5000)
