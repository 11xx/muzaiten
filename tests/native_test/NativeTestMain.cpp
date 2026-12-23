#include "NativeTest.h"

#include <algorithm>
#include <cstdio>
#include <exception>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nt::detail {

namespace {

struct ThreadContext {
    std::vector<DataRow> *collectingRows = nullptr;
    const std::any *activePayload = nullptr;
    std::string activeCaseName;
    std::string activeRowName;
    bool inActiveScope = false;
    std::vector<TestFailureAbort> deferredFailures;
};

ThreadContext &ctx()
{
    thread_local ThreadContext instance;
    return instance;
}

struct Selector {
    std::string raw;
    std::string caseName;
    std::optional<std::string> rowName;
};

struct CliOptions {
    bool listOnly = false;
    bool silent = false;
    int verbosity = 0;
    std::vector<Selector> selectors;
    std::string error;
};

CliOptions parseCli(int argc, char **argv)
{
    CliOptions opts;
    bool endOfFlags = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (!endOfFlags && arg == "--") {
            endOfFlags = true;
            continue;
        }
        if (!endOfFlags && !arg.empty() && arg.front() == '-') {
            if (arg == "--list" || arg == "-functions") {
                opts.listOnly = true;
                continue;
            }
            if (arg == "-v1") {
                opts.verbosity = 1;
                continue;
            }
            if (arg == "-v2") {
                opts.verbosity = 2;
                continue;
            }
            if (arg == "-vs") {
                continue;
            }
            if (arg == "-silent") {
                opts.silent = true;
                continue;
            }
            opts.error = "Unknown option: " + std::string(arg);
            return opts;
        }

        Selector sel;
        sel.raw = std::string(arg);
        const std::size_t colon = arg.find(':');
        if (colon == std::string_view::npos) {
            sel.caseName = std::string(arg);
        } else {
            sel.caseName = std::string(arg.substr(0, colon));
            sel.rowName = std::string(arg.substr(colon + 1));
        }
        opts.selectors.push_back(std::move(sel));
    }
    return opts;
}

std::string formatCaseLabel(std::string_view suiteName, std::string_view caseName, std::string_view rowName)
{
    std::string label;
    label.reserve(suiteName.size() + caseName.size() + rowName.size() + 6);
    label.append(suiteName);
    label.append("::");
    label.append(caseName);
    label.push_back('(');
    label.append(rowName);
    label.push_back(')');
    return label;
}

void printFail(std::string_view suiteName, std::string_view caseName, std::string_view rowName,
    const std::string &message, const char *file, int line)
{
    std::cout << "FAIL!  : " << formatCaseLabel(suiteName, caseName, rowName) << " " << message << "\n";
    if (file != nullptr && file[0] != '\0') {
        std::cout << "   Loc: [" << file << "(" << line << ")]\n";
    }
    std::cout.flush();
}

void printSkip(std::string_view suiteName, std::string_view caseName, std::string_view rowName,
    const std::string &reason, const char *file, int line)
{
    std::cout << "SKIP   : " << formatCaseLabel(suiteName, caseName, rowName) << " " << reason << "\n";
    if (file != nullptr && file[0] != '\0') {
        std::cout << "   Loc: [" << file << "(" << line << ")]\n";
    }
    std::cout.flush();
}

void printPass(bool silent, std::string_view suiteName, std::string_view caseName, std::string_view rowName)
{
    if (!silent) {
        std::cout << "PASS   : " << formatCaseLabel(suiteName, caseName, rowName) << "\n";
        std::cout.flush();
    }
}

struct DeferredScopeGuard {
    bool prevInScope = false;
    DeferredScopeGuard() noexcept
    {
        auto &c = ctx();
        prevInScope = c.inActiveScope;
        c.inActiveScope = true;
        c.deferredFailures.clear();
    }
    ~DeferredScopeGuard()
    {
        auto &c = ctx();
        c.deferredFailures.clear();
        c.inActiveScope = prevInScope;
    }
};

bool flushDeferredFailures(std::string_view suiteName, std::string_view caseName, std::string_view rowName)
{
    auto &c = ctx();
    if (c.deferredFailures.empty()) {
        return false;
    }
    for (const auto &f : c.deferredFailures) {
        printFail(suiteName, caseName, rowName, f.message, f.file, f.line);
    }
    c.deferredFailures.clear();
    return true;
}

enum class Outcome {
    Passed,
    Failed,
    Skipped,
};

struct RunStats {
    int passed = 0;
    int failed = 0;
    int skipped = 0;
};

void drainBetweenCases()
{
    if (auto *loop = muzaiten::native::EventLoop::current()) {
        for (int i = 0; i < 16; ++i) {
            if (!loop->runOnce(0)) {
                break;
            }
        }
    }
}

Outcome runSingleInvocation(
    const SuiteHooks &hooks,
    const RegisteredCase &tc,
    std::string_view rowName,
    const std::any *payload,
    bool silent)
{
    auto &c = ctx();
    c.activeCaseName = tc.name;
    c.activeRowName = std::string(rowName);
    c.activePayload = payload;

    struct ContextReset {
        ~ContextReset()
        {
            auto &tcx = ctx();
            tcx.activeCaseName.clear();
            tcx.activeRowName.clear();
            tcx.activePayload = nullptr;
        }
    } resetGuard;
    DeferredScopeGuard deferredGuard;

    Outcome outcome = Outcome::Passed;
    bool runBody = true;

    if (hooks.init) {
        try {
            hooks.init();
        } catch (const TestFailureAbort &f) {
            printFail(hooks.suiteName, tc.name, rowName, f.message, f.file, f.line);
            outcome = Outcome::Failed;
            runBody = false;
        } catch (const TestSkipAbort &s) {
            printSkip(hooks.suiteName, tc.name, rowName, s.reason, s.file, s.line);
            outcome = Outcome::Skipped;
            runBody = false;
        } catch (const std::exception &e) {
            printFail(hooks.suiteName, tc.name, rowName,
                std::string("Unhandled std::exception in init(): ") + e.what(), "", 0);
            outcome = Outcome::Failed;
            runBody = false;
        } catch (...) {
            printFail(hooks.suiteName, tc.name, rowName, "Unhandled unknown exception in init()", "", 0);
            outcome = Outcome::Failed;
            runBody = false;
        }
        if (flushDeferredFailures(hooks.suiteName, tc.name, rowName)) {
            outcome = Outcome::Failed;
            runBody = false;
        }
    }

    if (runBody) {
        try {
            tc.runFn();
        } catch (const TestFailureAbort &f) {
            printFail(hooks.suiteName, tc.name, rowName, f.message, f.file, f.line);
            outcome = Outcome::Failed;
        } catch (const TestSkipAbort &s) {
            printSkip(hooks.suiteName, tc.name, rowName, s.reason, s.file, s.line);
            outcome = Outcome::Skipped;
        } catch (const std::exception &e) {
            printFail(hooks.suiteName, tc.name, rowName,
                std::string("Unhandled std::exception: ") + e.what(), "", 0);
            outcome = Outcome::Failed;
        } catch (...) {
            printFail(hooks.suiteName, tc.name, rowName, "Unhandled unknown exception", "", 0);
            outcome = Outcome::Failed;
        }
        if (flushDeferredFailures(hooks.suiteName, tc.name, rowName)) {
            outcome = Outcome::Failed;
        }
    }

    if (hooks.cleanup) {
        try {
            hooks.cleanup();
        } catch (const TestFailureAbort &f) {
            printFail(hooks.suiteName, tc.name, rowName,
                "In cleanup(): " + f.message, f.file, f.line);
            outcome = Outcome::Failed;
        } catch (const TestSkipAbort &s) {
            if (outcome == Outcome::Passed) {
                printSkip(hooks.suiteName, tc.name, rowName, s.reason, s.file, s.line);
                outcome = Outcome::Skipped;
            }
        } catch (const std::exception &e) {
            printFail(hooks.suiteName, tc.name, rowName,
                std::string("Unhandled std::exception in cleanup(): ") + e.what(), "", 0);
            outcome = Outcome::Failed;
        } catch (...) {
            printFail(hooks.suiteName, tc.name, rowName, "Unhandled unknown exception in cleanup()", "", 0);
            outcome = Outcome::Failed;
        }
        if (flushDeferredFailures(hooks.suiteName, tc.name, rowName)) {
            outcome = Outcome::Failed;
        }
    }

    drainBetweenCases();

    if (outcome == Outcome::Passed) {
        printPass(silent, hooks.suiteName, tc.name, rowName);
    }
    return outcome;
}

const RegisteredCase *findCase(const SuiteHooks &hooks, std::string_view name)
{
    for (const auto &tc : hooks.cases) {
        if (tc.name == name) {
            return &tc;
        }
    }
    return nullptr;
}

} // namespace

void pushDataRow(DataRow row)
{
    auto &c = ctx();
    if (c.collectingRows == nullptr) {
        failAt(__FILE__, __LINE__, "nt::addRow() called outside of a *_data() function");
    }
    c.collectingRows->push_back(std::move(row));
}

const std::any &currentRowPayload()
{
    auto &c = ctx();
    if (c.activePayload == nullptr) {
        failAt(__FILE__, __LINE__, "nt::fetch() called outside of a data-driven test case");
    }
    return *c.activePayload;
}

std::string_view currentCaseName() noexcept
{
    return ctx().activeCaseName;
}

std::string_view currentRowName() noexcept
{
    return ctx().activeRowName;
}

[[noreturn]] void failAt(const char *file, int line, std::string message)
{
    throw TestFailureAbort{std::move(message), file, line};
}

[[noreturn]] void skipAt(const char *file, int line, std::string reason)
{
    throw TestSkipAbort{std::move(reason), file, line};
}

void recordFailureAt(const char *file, int line, std::string message) noexcept
{
    try {
        auto &c = ctx();
        if (c.inActiveScope) {
            c.deferredFailures.push_back(TestFailureAbort{std::move(message), file, line});
            return;
        }
        std::cerr << "FAIL!  : " << message;
        if (file != nullptr && file[0] != '\0') {
            std::cerr << " [" << file << "(" << line << ")]";
        }
        std::cerr << "\n";
        std::cerr.flush();
    } catch (...) {
    }
}

std::string describeCurrentException()
{
    try {
        if (const auto ep = std::current_exception()) {
            std::rethrow_exception(ep);
        }
    } catch (const std::exception &e) {
        return std::string(e.what());
    } catch (...) {
        return std::string("<unknown exception>");
    }
    return std::string("<no active exception>");
}

int executeSuite(const SuiteHooks &hooks, int argc, char **argv)
{
    const CliOptions opts = parseCli(argc, argv);
    if (!opts.error.empty()) {
        std::cerr << opts.error << "\n";
        return 2;
    }

    if (opts.listOnly) {
        for (const auto &tc : hooks.cases) {
            std::cout << tc.name << "\n";
        }
        return 0;
    }

    // Validate all requested case names before executing anything.
    struct PlannedTarget {
        const RegisteredCase *tc = nullptr;
        std::optional<std::string> rowName;
        std::string rawSelector;
    };

    std::vector<PlannedTarget> plan;
    if (opts.selectors.empty()) {
        plan.reserve(hooks.cases.size());
        for (const auto &tc : hooks.cases) {
            plan.push_back(PlannedTarget{&tc, std::nullopt, tc.name});
        }
    } else {
        bool hadInvalidSelector = false;
        for (const auto &sel : opts.selectors) {
            const RegisteredCase *tc = findCase(hooks, sel.caseName);
            if (tc == nullptr) {
                std::cerr << "Unknown test case selector: " << sel.raw << "\n";
                hadInvalidSelector = true;
                continue;
            }
            if (sel.rowName.has_value() && !tc->hasData) {
                std::cerr << "Test case '" << tc->name << "' has no data rows (selector: " << sel.raw << ")\n";
                hadInvalidSelector = true;
                continue;
            }
            plan.push_back(PlannedTarget{tc, sel.rowName, sel.raw});
        }
        if (hadInvalidSelector) {
            return 1;
        }
    }

    if (!opts.silent) {
        std::cout << "********* Start testing of " << hooks.suiteName << " *********\n";
    }

    RunStats stats;
    bool runCases = true;
    bool unmatchedRow = false;

    if (hooks.initTestCase) {
        DeferredScopeGuard deferredGuard;
        bool failed = false;
        try {
            hooks.initTestCase();
        } catch (const TestFailureAbort &f) {
            printFail(hooks.suiteName, "initTestCase", "", f.message, f.file, f.line);
            ++stats.failed;
            runCases = false;
            failed = true;
        } catch (const TestSkipAbort &s) {
            printSkip(hooks.suiteName, "initTestCase", "", s.reason, s.file, s.line);
            ++stats.skipped;
            runCases = false;
            failed = true;
        } catch (const std::exception &e) {
            printFail(hooks.suiteName, "initTestCase", "",
                std::string("Unhandled std::exception: ") + e.what(), "", 0);
            ++stats.failed;
            runCases = false;
            failed = true;
        } catch (...) {
            printFail(hooks.suiteName, "initTestCase", "", "Unhandled unknown exception", "", 0);
            ++stats.failed;
            runCases = false;
            failed = true;
        }
        if (flushDeferredFailures(hooks.suiteName, "initTestCase", "")) {
            if (!failed) {
                ++stats.failed;
            }
            runCases = false;
            failed = true;
        }
        if (!failed && !opts.silent) {
            printPass(opts.silent, hooks.suiteName, "initTestCase", "");
        }
    }

    auto recordOutcome = [&stats](Outcome o) {
        switch (o) {
        case Outcome::Passed: ++stats.passed; break;
        case Outcome::Failed: ++stats.failed; break;
        case Outcome::Skipped: ++stats.skipped; break;
        }
    };

    if (runCases) {
        for (const auto &target : plan) {
            const RegisteredCase &tc = *target.tc;
            if (!tc.hasData) {
                recordOutcome(runSingleInvocation(hooks, tc, "", nullptr, opts.silent));
                continue;
            }

            std::vector<DataRow> rows;
            bool dataOk = true;
            {
                auto &c = ctx();
                c.collectingRows = &rows;
                struct CollectGuard {
                    ~CollectGuard() { ctx().collectingRows = nullptr; }
                } guard;

                try {
                    tc.dataFn();
                } catch (const TestFailureAbort &f) {
                    printFail(hooks.suiteName, tc.name + "_data", "", f.message, f.file, f.line);
                    ++stats.failed;
                    dataOk = false;
                } catch (const TestSkipAbort &s) {
                    printSkip(hooks.suiteName, tc.name + "_data", "", s.reason, s.file, s.line);
                    ++stats.skipped;
                    dataOk = false;
                } catch (const std::exception &e) {
                    printFail(hooks.suiteName, tc.name + "_data", "",
                        std::string("Unhandled std::exception: ") + e.what(), "", 0);
                    ++stats.failed;
                    dataOk = false;
                } catch (...) {
                    printFail(hooks.suiteName, tc.name + "_data", "", "Unhandled unknown exception", "", 0);
                    ++stats.failed;
                    dataOk = false;
                }
            }

            if (!dataOk) {
                continue;
            }

            if (target.rowName.has_value()) {
                bool matched = false;
                for (const auto &row : rows) {
                    if (row.name == *target.rowName) {
                        matched = true;
                        recordOutcome(runSingleInvocation(hooks, tc, row.name, &row.payload, opts.silent));
                    }
                }
                if (!matched) {
                    std::cerr << "Unknown test data row selector: " << target.rawSelector << "\n";
                    ++stats.failed;
                    unmatchedRow = true;
                }
            } else {
                if (rows.empty()) {
                    printSkip(hooks.suiteName, tc.name, "", "No data rows produced", "", 0);
                    ++stats.skipped;
                    continue;
                }
                for (const auto &row : rows) {
                    recordOutcome(runSingleInvocation(hooks, tc, row.name, &row.payload, opts.silent));
                }
            }
        }
    }

    if (hooks.cleanupTestCase) {
        DeferredScopeGuard deferredGuard;
        bool failed = false;
        bool skipped = false;
        try {
            hooks.cleanupTestCase();
        } catch (const TestFailureAbort &f) {
            printFail(hooks.suiteName, "cleanupTestCase", "", f.message, f.file, f.line);
            ++stats.failed;
            failed = true;
        } catch (const TestSkipAbort &s) {
            printSkip(hooks.suiteName, "cleanupTestCase", "", s.reason, s.file, s.line);
            skipped = true;
        } catch (const std::exception &e) {
            printFail(hooks.suiteName, "cleanupTestCase", "",
                std::string("Unhandled std::exception: ") + e.what(), "", 0);
            ++stats.failed;
            failed = true;
        } catch (...) {
            printFail(hooks.suiteName, "cleanupTestCase", "", "Unhandled unknown exception", "", 0);
            ++stats.failed;
            failed = true;
        }
        if (flushDeferredFailures(hooks.suiteName, "cleanupTestCase", "")) {
            if (!failed) {
                ++stats.failed;
            }
            failed = true;
        }
        if (!failed && !skipped && !opts.silent) {
            printPass(opts.silent, hooks.suiteName, "cleanupTestCase", "");
        }
    }

    std::cout << "Totals: " << stats.passed << " passed, " << stats.failed << " failed, "
              << stats.skipped << " skipped\n";
    if (!opts.silent) {
        std::cout << "********* Finished testing of " << hooks.suiteName << " *********\n";
    }
    std::cout.flush();

    return (stats.failed > 0 || unmatchedRow) ? 1 : 0;
}

} // namespace nt::detail
