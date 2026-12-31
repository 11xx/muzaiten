// Calls the upgrade the way the player does: from a thread of its own, without
// an event loop or a console. Options hold it at a phase, spoil its private
// copy, or stop it, so that a check can look at every way it can end.

#include "app/LegacyUpgrade.h"
#include "native/Json.h"

#include <sqlite3.h>

#include <chrono>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;
using LegacyUpgrade::Phase;

void spoil(const fs::path &area, const std::string &name, const std::string &sql)
{
    for (const auto &entry : fs::recursive_directory_iterator(area)) {
        if (entry.path().filename() != name || entry.path().native().find("legacy-bridge") == std::string::npos) continue;
        sqlite3 *raw = nullptr;
        const int status = sqlite3_open_v2(entry.path().c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr);
        const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
        if (status != SQLITE_OK || sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK)
            throw std::runtime_error(sqlite3_errmsg(raw));
        return;
    }
    throw std::runtime_error("no private copy of " + name);
}

// Takes one setting out of the new library once it has been written there.
void lose(const fs::path &generations, const std::string &key)
{
    if (!fs::exists(generations)) return;
    for (const auto &generation : fs::directory_iterator(generations)) {
        const auto file = generation.path() / "bridge-runtime/data/library.sqlite";
        if (!fs::exists(file)) continue;
        sqlite3 *raw = nullptr;
        const int status = sqlite3_open_v2(file.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr);
        const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
        if (status == SQLITE_OK) // A store that is still being written is tried again.
            sqlite3_exec(raw, ("DELETE FROM app_settings WHERE key='" + key + "'").c_str(), nullptr, nullptr, nullptr);
    }
}

void checkComparison()
{
    using LegacyUpgrade::Count;
    if (LegacyUpgrade::firstDifference({}) || LegacyUpgrade::firstDifference({{"files", 3, 3}}))
        throw std::runtime_error("equal counts differ");
    const std::vector<Count> counts{{"files", 3, 3}, {"ratings", 2, 1}, {"listens", 5, 6}};
    const auto *found = LegacyUpgrade::firstDifference(counts);
    if (!found || found->name != "ratings") throw std::runtime_error("the first difference is not named");
}

}

int main(int argc, char **argv)
{
    try {
        checkComparison();
        std::vector<std::string> arguments(argv + 1, argv + argc);
        LegacyUpgrade::Options options;
        options.profile = AppPaths::resolveProfile();
        std::string stopAt, killAt, spoiled, sql, lost;
        std::size_t calls = 1;
        bool timed = false;
        for (std::size_t i = 0; i < arguments.size(); ++i) {
            const auto &option = arguments[i];
            if (option == "--choose-old") return LegacyUpgrade::recordOldStorageChoice(options.profile) ? 0 : 1;
            if (option == "--check") options.checkOnly = true;
            else if (option == "--requested") options.requested = true;
            else if (option == "--owned") options.instanceOwned = true;
            else if (option == "--together") calls = 2;
            else if (option == "--times") timed = true;
            else if (option == "--stop") stopAt = arguments.at(++i);
            else if (option == "--kill") killAt = arguments.at(++i);
            else if (option == "--lose") lost = arguments.at(++i);
            else if (option == "--spoil") { spoiled = arguments.at(++i); sql = arguments.at(++i); }
            else throw std::runtime_error("unknown option " + option);
        }
        std::vector<LegacyUpgrade::Outcome> outcomes(calls);
        std::vector<std::thread> threads;
        for (auto &outcome : outcomes)
            threads.emplace_back([&, stopping = false, last = std::string(), begun = std::chrono::steady_clock::now()] mutable {
                auto own = options;
                own.stopped = [&] {
                    if (!lost.empty() && last == "switch") lose(fs::path(options.profile.data) / "generations", lost);
                    return stopping;
                };
                own.progress = [&](Phase phase, std::uint64_t done, std::uint64_t total) {
                    if (done > total) throw std::runtime_error("progress passes its total");
                    const std::string name(LegacyUpgrade::phaseName(phase));
                    if (name == last) return;
                    last = name;
                    if (timed) {
                        rusage usage{};
                        getrusage(RUSAGE_SELF, &usage);
                        const auto now = std::chrono::steady_clock::now();
                        std::cerr << name << ' ' << std::chrono::duration<double>(now - begun).count() << ' '
                                  << static_cast<double>(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) << ' '
                                  << usage.ru_maxrss << std::endl;
                    }
                    if (name == killAt) std::raise(SIGKILL);
                    if (name == stopAt) stopping = true;
                    if (phase == Phase::Verify && !spoiled.empty())
                        spoil(LegacyUpgrade::workspace(options.profile), spoiled, sql);
                };
                outcome = LegacyUpgrade::run(own);
            });
        for (auto &thread : threads) thread.join();
        for (const auto &outcome : outcomes) std::cout << muzaiten::native::dumpJson(outcome.json()) << '\n';
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 2;
    }
}
