#include "app/RecoveryFolder.h"
#include "domain/ProcessCoordinator.h"
#include "native/Json.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

using namespace muzaiten::domain;
namespace fs = std::filesystem;
namespace nj = muzaiten::native;

namespace {
std::atomic<long> skippedSeconds = 0;
}

// The delays before another attempt are minutes long. The event loop and the
// recovery folder read their clocks through this definition, so a test can move
// past a delay at once.
extern "C" int clock_gettime(clockid_t clock, struct timespec *now)
{
    const auto status = static_cast<int>(::syscall(SYS_clock_gettime, clock, now));
    if (status == 0 && (clock == CLOCK_MONOTONIC || clock == CLOCK_REALTIME)) now->tv_sec += skippedSeconds.load();
    return status;
}

namespace {

// Refuses every new byte in a file, as a full disk does.
class FullDisk {
public:
    FullDisk()
    {
        std::signal(SIGXFSZ, SIG_IGN);
        NT_COMPARE(::getrlimit(RLIMIT_FSIZE, &before), 0);
        const rlimit none{0, before.rlim_max};
        NT_COMPARE(::setrlimit(RLIMIT_FSIZE, &none), 0);
    }
    ~FullDisk() { (void)::setrlimit(RLIMIT_FSIZE, &before); }

private:
    rlimit before {};
};

} // namespace

// A failure that can pass by itself must not end the automatic copies of a
// store that has no further changes.
class RecoveryRetryTest final {
public:
    NT_SUITE(RecoveryRetryTest)
        NT_DATA_CASE(copiesAgainOnceTheDiskHasRoom)
        NT_CASE(copiesAgainOnceTheDriveIsBack)
        NT_CASE(answersOtherReadsDuringACopy)
        NT_CASE(startsWithTheVerifiedCopy)
        NT_CASE(failuresGetRarerAcrossStarts)
    NT_END_SUITE()

    void initTestCase()
    {
        std::error_code ec;
        root = fs::canonical(fixture.path(), ec);
        NT_VERIFY(!ec);
        for (const auto *variable : {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME"})
            NT_COMPARE(::setenv(variable, (root / variable).c_str(), 1), 0);
        const auto profileRoot = root / "profile";
        NT_COMPARE(::mkdir(profileRoot.c_str(), 0700), 0);
        profile = {profileRoot.string(), (profileRoot / "data").string(), (profileRoot / "state").string(),
            (profileRoot / "cache").string(), (profileRoot / "config").string()};
        NT_COMPARE(::mkdir(profile.state.c_str(), 0700), 0);
        fs::create_directories(root / "refused/muzaiten");
        NT_VERIFY(nt::writeFile(root / "refused/muzaiten/checkpoint-scratch", "not a directory"));
        const auto path = HistoryPath::checked(profile, GenerationId::mint());
        NT_VERIFY2(path.has_value(), path ? "" : path.error().detail);
        std::optional<CoreResult<void>> ready;
        owner = muzaiten::test::makeProcessCoordinator(*path, DomainOpen::InitializePair,
            [&](CoreResult<void> result) { ready = std::move(result); });
        NT_VERIFY(nt::waitFor([&] { return ready.has_value(); }, 10000));
        NT_VERIFY2(ready->has_value(), *ready ? "" : ready->error().detail);
    }

    void copiesAgainOnceTheDiskHasRoom_data()
    {
        nt::addRow("cache-disk", std::string("cache"));
        // Without a usable scratch directory the first file that a copy writes
        // is in the recovery folder.
        nt::addRow("recovery-disk", std::string("refused"));
    }

    void copiesAgainOnceTheDiskHasRoom()
    {
        const auto cache = nt::fetch<std::string>();
        NT_COMPARE(::setenv("XDG_CACHE_HOME", (root / cache).c_str(), 1), 0);
        const auto drive = root / std::string(nt::currentRowName());
        NT_COMPARE(::mkdir(drive.c_str(), 0700), 0);
        RecoveryFolder recovery(*owner, profile);
        const auto idle = [&] { return !nj::getBool(recovery.status(), "busy"); };
        const auto chosen = recovery.choose(drive.string());
        NT_VERIFY2(chosen.empty(), chosen);
        {
            const FullDisk full;
            // Each attempt fails, however long the disk stays full.
            for (int attempt = 0; attempt < 6; ++attempt) {
                bool started = false;
                auto connection = recovery.changed.connectScoped([&] { started = started || !idle(); });
                NT_VERIFY2(nt::waitFor([&] { return started && idle(); }, 15000),
                    "attempt " + std::to_string(attempt) + " did not run");
                NT_VERIFY(!nj::getBool(recovery.status(), "current"));
                NT_VERIFY(!nj::getString(recovery.status(), "error").empty());
                skippedSeconds += 86400;
            }
        }
        NT_VERIFY(nt::waitFor([&] { return nj::getBool(recovery.status(), "current"); }, 15000));
        NT_COMPARE(nj::getString(recovery.status(), "error"), std::string());
    }

    void copiesAgainOnceTheDriveIsBack()
    {
        NT_COMPARE(::setenv("XDG_CACHE_HOME", (root / "cache").c_str(), 1), 0);
        const auto drive = root / "removable";
        const auto unplugged = root / "unplugged";
        NT_COMPARE(::mkdir(drive.c_str(), 0700), 0);
        RecoveryFolder recovery(*owner, profile);
        bool removed = false, returned = false;
        auto connection = recovery.changed.connectScoped([&] {
            if (!removed && nj::getBool(recovery.status(), "busy")) {
                removed = true;
                NT_COMPARE(::rename(drive.c_str(), unplugged.c_str()), 0);
            } else if (removed && !returned && nj::getBool(recovery.status(), "unavailable")) {
                returned = true;
                NT_COMPARE(::rename(unplugged.c_str(), drive.c_str()), 0);
            }
        });
        const auto chosen = recovery.choose(drive.string());
        NT_VERIFY2(chosen.empty(), chosen);
        NT_VERIFY(nt::waitFor([&] { return removed && returned; }, 15000));
        NT_VERIFY(nt::waitFor([&] { return nj::getBool(recovery.status(), "current"); }, 15000));
    }

    // A copy gives way to a read that a listener waits for, and so does its thread.
    void answersOtherReadsDuringACopy()
    {
        std::atomic_bool copying = false, release = false, copied = false, answered = false;
        std::atomic_int priority = 0;
        const auto finished = [](std::atomic_bool &flag) {
            return [&flag](CoreResult<PairedCut> cut) { NT_VERIFY(cut.has_value()); flag = true; };
        };
        for (int copy = 0; copy < 2; ++copy) {
            copying = release = copied = answered = false;
            NT_VERIFY(owner->readPair(owner->aliveToken(), [&](const PairedRead &, const auto &) -> CoreResult<void> {
                priority = ::getpriority(PRIO_PROCESS, 0);
                copying = true;
                while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                return {};
            }, finished(copied), {}, PairReadAccounting::WalGrowth).has_value());
            NT_VERIFY(nt::waitFor([&] { return copying.load(); }, 10000));
            NT_VERIFY(owner->readPair(owner->aliveToken(), [](const PairedRead &, const auto &) -> CoreResult<void> {
                return {};
            }, finished(answered)).has_value());
            NT_VERIFY(nt::waitFor([&] { return answered.load(); }, 10000));
            NT_VERIFY(!copied);
            NT_COMPARE(priority.load(), 19);
            release = true;
            NT_VERIFY(nt::waitFor([&] { return copied.load(); }, 10000));
        }
    }

    // The files of the last copy and the library are as they were, so the next
    // start reads neither. A file that was touched is copied over at once.
    void startsWithTheVerifiedCopy()
    {
        const auto drive = root / "kept";
        NT_COMPARE(::mkdir(drive.c_str(), 0700), 0);
        {
            RecoveryFolder first(*owner, profile);
            const auto chosen = first.choose(drive.string());
            NT_VERIFY2(chosen.empty(), chosen);
            NT_VERIFY(nt::waitFor([&] { return nj::getBool(first.status(), "current"); }, 15000));
        }
        {
            RecoveryFolder second(*owner, profile);
            NT_VERIFY(nj::getBool(second.status(), "current"));
            NT_COMPARE(copiesWithin(second, 60), 0);
        }
        for (const auto &entry : fs::recursive_directory_iterator(drive))
            if (entry.path().extension() == ".mlb") fs::last_write_time(entry.path(), fs::file_time_type::clock::now());
        RecoveryFolder third(*owner, profile);
        NT_VERIFY(!nj::getBool(third.status(), "current"));
        NT_COMPARE(copiesWithin(third, 60), 1);
        NT_VERIFY(nj::getBool(third.status(), "current"));
    }

    // Half an hour with a refused copy costs a few attempts, however often the
    // player starts, and the listener hears of it once.
    void failuresGetRarerAcrossStarts()
    {
        const auto drive = root / "full";
        NT_COMPARE(::mkdir(drive.c_str(), 0700), 0);
        // The last copy cannot be read while the choice can be saved.
        const auto refuse = [&](bool refused) {
            for (const auto &entry : fs::recursive_directory_iterator(drive))
                if (entry.path().extension() == ".mlb")
                    NT_COMPARE(::chmod(entry.path().c_str(), refused ? 0 : 0600), 0);
        };
        {
            RecoveryFolder recovery(*owner, profile);
            const auto chosen = recovery.choose(drive.string());
            NT_VERIFY2(chosen.empty(), chosen);
            NT_VERIFY(nt::waitFor([&] { return nj::getBool(recovery.status(), "current"); }, 15000));
        }
        refuse(true);
        int attempts = 0, warnings = 0;
        std::string told;
        for (int start = 0; start < 4; ++start) {
            RecoveryFolder recovery(*owner, profile);
            auto connection = recovery.warning.connectScoped([&](const std::string &text) { ++warnings; told = text; });
            attempts += copiesWithin(recovery, 6 * 60);
            const auto status = recovery.status();
            NT_VERIFY(!nj::getBool(status, "current"));
            NT_VERIFY(nj::getString(status, "error").contains("The last good copy is from "));
        }
        NT_VERIFY2(attempts >= 3 && attempts <= 4, std::to_string(attempts));
        NT_COMPARE(warnings, 1);
        NT_VERIFY(told.contains("3 attempts have failed since "));
        refuse(false);
        RecoveryFolder recovery(*owner, profile);
        recovery.retry();
        NT_VERIFY(nt::waitFor([&] { return nj::getBool(recovery.status(), "current"); }, 15000));
        NT_COMPARE(nj::getInt64(recovery.status(), "failures", -1), std::int64_t(0));
        NT_COMPARE(nj::getString(recovery.status(), "error"), std::string());
    }

private:
    // Moves the clock on in steps of ten seconds and counts the copies that start.
    int copiesWithin(RecoveryFolder &recovery, int seconds)
    {
        int copies = 0;
        bool busy = false;
        auto connection = recovery.changed.connectScoped([&] {
            const bool now = nj::getBool(recovery.status(), "busy");
            copies += now && !busy;
            busy = now;
        });
        for (int passed = 0; passed < seconds; passed += 10) {
            skippedSeconds += 10;
            NT_WAIT(20);
            NT_VERIFY(nt::waitFor([&] { return !busy; }, 15000));
        }
        return copies;
    }

    const nt::TempDir fixture;
    fs::path root;
    AppPaths::Profile profile;
    muzaiten::test::ProcessCoordinator owner;
};

NT_MAIN(RecoveryRetryTest)
