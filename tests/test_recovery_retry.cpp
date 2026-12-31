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
#include <systemd/sd-bus.h>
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
// How far the clock on the wall is from where it would be, after a sleep or a change by hand.
std::atomic<long> wallSeconds = 0;
}

// The delays before another attempt are minutes long. The event loop and the
// recovery folder read their clocks through this definition, so a test can move
// past a delay at once.
extern "C" int clock_gettime(clockid_t clock, struct timespec *now)
{
    const auto status = static_cast<int>(::syscall(SYS_clock_gettime, clock, now));
    if (status == 0 && (clock == CLOCK_MONOTONIC || clock == CLOCK_REALTIME)) now->tv_sec += skippedSeconds.load();
    if (status == 0 && clock == CLOCK_REALTIME) now->tv_sec += wallSeconds.load();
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
        NT_CASE(refusesAnotherLibraryAtEqualCounters)
        NT_CASE(countsEachSegmentOnceTowardsTheLimit)
        NT_CASE(limitsTheReadOfThePublishedChain)
        NT_CASE(survivesACopyThatCannotStart)
        NT_CASE(failuresGetRarerAcrossStarts)
        NT_CASE(copiesOnceAnUnansweringFolderAnswers)
        NT_CASE(checksAnUnansweringFolderDuringChanges)
        NT_CASE(keepsALongChoiceReadable)
        NT_CASE(waitsNoLongerThanPlannedAfterASleep)
        NT_CASE(waitsNoLongerThanPlannedAfterAClockChange)
        NT_CASE(keepsTheWarningUntilItIsGiven)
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
                const auto error = nj::getString(recovery.status(), "error");
                NT_VERIFY2(error.contains(attempt == 0 ? " 1 attempt has failed" : " attempts have failed since "), error);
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
    // start reads neither. A file that was touched is read again.
    void startsWithTheVerifiedCopy()
    {
        const auto drive = root / "kept";
        NT_COMPARE(::mkdir(drive.c_str(), 0700), 0);
        const auto first = copy(*owner, drive);
        NT_VERIFY2(first.has_value(), first ? "" : first.error().detail);
        NT_VERIFY(first->published && first->compared && !first->source.coreStamp.empty() && !first->source.historyStamp.empty());

        const auto kept = copy(*owner, drive, {}, CheckpointKnown{first->source, first->verifiedFiles});
        NT_VERIFY(kept.has_value() && !kept->published && !kept->compared && !kept->filesRead);
        NT_VERIFY(kept->source == first->source && kept->verifiedFiles == first->verifiedFiles);
        const auto reread = copy(*owner, drive, {}, CheckpointKnown{first->source, {}});
        NT_VERIFY(reread.has_value() && !reread->published && !reread->compared && reread->filesRead);

        // A reading of the same counters without the stamps proves nothing.
        auto other = first->source;
        other.coreStamp = "another write";
        const auto compared = copy(*owner, drive, {}, CheckpointKnown{other, first->verifiedFiles});
        NT_VERIFY(compared.has_value() && !compared->published && compared->compared && compared->filesRead);

        const auto chosen = root / "kept-folder";
        NT_COMPARE(::mkdir(chosen.c_str(), 0700), 0);
        for (int start = 0; start < 2; ++start) {
            RecoveryFolder recovery(*owner, profile);
            if (start == 0) NT_COMPARE(recovery.choose(chosen.string()), std::string());
            NT_COMPARE(copiesWithin(recovery, 60), 1);
            NT_VERIFY(nj::getBool(recovery.status(), "current"));
        }
    }

    // Two edits after the same backup give the library the same counters with
    // other holdings. The copy of the first is not a copy of the second.
    void refusesAnotherLibraryAtEqualCounters()
    {
        const auto base = root / "restored";
        NT_COMPARE(::mkdir(base.c_str(), 0700), 0);
        const AppPaths::Profile own{base.string(), (base / "data").string(), (base / "state").string(),
            (base / "cache").string(), (base / "config").string()};
        NT_COMPARE(::mkdir(own.state.c_str(), 0700), 0);
        const auto drive = root / "restored-copies";
        NT_COMPARE(::mkdir(drive.c_str(), 0700), 0);
        const auto path = HistoryPath::checked(own, GenerationId::mint());
        NT_VERIFY(path.has_value());
        const auto ignore = [&](DomainOpen mode, const std::string &genre, const auto &then) {
            std::optional<CoreResult<void>> ready;
            auto store = muzaiten::test::makeProcessCoordinator(*path, mode, [&](CoreResult<void> result) { ready = std::move(result); });
            NT_VERIFY(nt::waitFor([&] { return ready.has_value(); }, 10000));
            NT_VERIFY2(ready->has_value(), *ready ? "" : ready->error().detail);
            if (!genre.empty()) {
                bool done = false;
                NT_VERIFY(store->submit(store->aliveToken(), EditIgnoredRadioGenre{genre, true, false},
                    [&](auto result) { NT_VERIFY(result.has_value()); done = true; }).has_value());
                NT_VERIFY(nt::waitFor([&] { return done; }, 10000));
            }
            then(*store);
            bool closed = false;
            store->close([&] { closed = true; });
            NT_VERIFY(nt::waitFor([&] { return closed; }, 10000));
        };
        ignore(DomainOpen::InitializePair, {}, [](auto &) {});
        fs::copy(own.data, base / "backup", fs::copy_options::recursive);
        const auto current = [&] {
            for (const auto &entry : fs::recursive_directory_iterator(drive))
                if (entry.path().filename() == "current.cbor") return nt::readFile(entry.path());
            return std::optional<std::string>();
        };
        ignore(DomainOpen::ExistingPair, "jazz", [&](auto &store) {
            RecoveryFolder recovery(store, own);
            NT_COMPARE(recovery.choose(drive.string()), std::string());
            NT_VERIFY(nt::waitFor([&] { return nj::getBool(recovery.status(), "current"); }, 15000));
        });
        const auto saved = current();
        fs::remove_all(own.data);
        fs::copy(base / "backup", own.data, fs::copy_options::recursive);
        for (const auto &entry : fs::recursive_directory_iterator(own.data))
            NT_COMPARE(::chmod(entry.path().c_str(), entry.is_directory() ? 0700 : 0600), 0);
        NT_COMPARE(::chmod(own.data.c_str(), 0700), 0);
        // Without an edit the library is behind the copy, with one it is beside it.
        for (const std::string genre : {"", "rock"})
            ignore(DomainOpen::ExistingPair, genre, [&](auto &store) {
                RecoveryFolder recovery(store, own);
                recovery.retry();
                (void)copiesWithin(recovery, 30);
                const auto status = recovery.status();
                NT_VERIFY(!nj::getBool(status, "current"));
                NT_VERIFY2(nj::getString(status, "error").contains("set back to an earlier state"), nj::getString(status, "error"));
            });
        NT_VERIFY(saved.has_value() && current() == saved);
    }

    // The files of a chain are read twice, and their size counts once.
    void countsEachSegmentOnceTowardsTheLimit()
    {
        const auto drive = root / "sizes";
        NT_COMPARE(::mkdir(drive.c_str(), 0700), 0);
        NT_VERIFY(copy(*owner, drive).has_value());
        ignoreGenre("dub");
        const auto second = copy(*owner, drive);
        NT_VERIFY(second.has_value() && second->manifest.segments.size() == 2);
        CheckpointLimits limits;
        limits.serializedBytes = 0;
        for (const auto &entry : fs::recursive_directory_iterator(drive))
            if (entry.path().extension() == ".mlb") limits.serializedBytes += entry.file_size();
        const auto verified = verifyCheckpoint(drive, second->manifest.lineage, limits);
        NT_VERIFY2(verified.has_value(), verified ? "" : verified.error().detail);
        --limits.serializedBytes;
        NT_VERIFY(!verifyCheckpoint(drive, second->manifest.lineage, limits).has_value());
    }

    // The snapshots stay pinned while the published files are read. The limit
    // ends that read before the damage at the end of a file is found.
    void limitsTheReadOfThePublishedChain()
    {
        const auto drive = root / "limits";
        NT_COMPARE(::mkdir(drive.c_str(), 0700), 0);
        const auto first = copy(*owner, drive);
        NT_VERIFY(first.has_value());
        CheckpointLimits limits;
        limits.pinnedTime = std::chrono::milliseconds(0);
        const auto refused = [&](const std::optional<CheckpointKnown> &known) {
            const auto late = copy(*owner, drive, limits, known);
            NT_VERIFY(!late.has_value());
            NT_COMPARE(late.error().detail, std::string("Pinned checkpoint exceeded its time limit"));
        };
        refused(CheckpointKnown{first->source, first->verifiedFiles});
        refused(CheckpointKnown{first->source, {}});
        for (const auto &entry : fs::recursive_directory_iterator(drive))
            if (entry.path().extension() == ".mlb") fs::resize_file(entry.path(), entry.file_size() - 1);
        refused({});
    }

    // Without a thread for the copy the library stays usable, and the next copy works.
    void survivesACopyThatCannotStart()
    {
        const auto drive = root / "no-thread";
        NT_COMPARE(::mkdir(drive.c_str(), 0700), 0);
        const auto scan = [](const PairedRead &, const auto &) -> CoreResult<void> { return {}; };
        std::optional<CoreResult<PairedCut>> reply;
        {
            rlimit before{};
            NT_COMPARE(::getrlimit(RLIMIT_NOFILE, &before), 0);
            const rlimit none{0, before.rlim_max};
            NT_COMPARE(::setrlimit(RLIMIT_NOFILE, &none), 0);
            const auto sent = owner->readPair(owner->aliveToken(), scan, [&](CoreResult<PairedCut> cut) { reply = std::move(cut); },
                {}, PairReadAccounting::WalGrowth);
            NT_COMPARE(::setrlimit(RLIMIT_NOFILE, &before), 0);
            NT_VERIFY(sent.has_value());
        }
        NT_VERIFY(nt::waitFor([&] { return reply.has_value(); }, 10000));
        NT_VERIFY(!reply->has_value() && reply->error().code == CoreErrorCode::ResourceRefused);
        ignoreGenre("noise");
        NT_VERIFY(copy(*owner, drive).has_value());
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
            attempts += copiesWithin(recovery, 6 * 60);
            if (const auto text = recovery.pendingWarning(); !text.empty()) {
                ++warnings;
                told = text;
                recovery.warningGiven();
                NT_COMPARE(recovery.pendingWarning(), std::string());
            }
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

    // The folder fails one check and answers again. Nothing else happens in it.
    void copiesOnceAnUnansweringFolderAnswers() { copiesAfterAFailedCheck("unanswering", false); }

    // Listens and ratings arrive more often than the folder is checked.
    void checksAnUnansweringFolderDuringChanges() { copiesAfterAFailedCheck("busy", true); }

    void copiesAfterAFailedCheck(const std::string &name, bool changing)
    {
        const auto drive = root / name;
        NT_COMPARE(::mkdir(drive.c_str(), 0700), 0);
        RecoveryFolder recovery(*owner, profile);
        NT_COMPARE(recovery.choose(drive.string()), std::string());
        NT_VERIFY(nt::waitFor([&] { return nj::getBool(recovery.status(), "current"); }, 15000));
        ignoreGenre("drone " + name);
        skippedSeconds += 3600;
        {
            rlimit before{};
            NT_COMPARE(::getrlimit(RLIMIT_NOFILE, &before), 0);
            const rlimit none{0, before.rlim_max};
            NT_COMPARE(::setrlimit(RLIMIT_NOFILE, &none), 0);
            const bool failed = nt::waitFor([&] { return nj::getBool(recovery.status(), "unavailable"); }, 5000);
            NT_COMPARE(::setrlimit(RLIMIT_NOFILE, &before), 0);
            NT_VERIFY(failed);
        }
        int copies = 0;
        for (int passed = 0; passed < 600; passed += 120) {
            if (changing) ignoreGenre(name + std::to_string(passed));
            copies += copiesWithin(recovery, 120);
        }
        NT_VERIFY(changing ? copies > 0 : copies == 1);
        NT_VERIFY(nj::getBool(recovery.status(), "current"));
    }

    // The list of files gives way when the saved choice would become too long to read.
    void keepsALongChoiceReadable()
    {
        const auto drive = root / "long";
        NT_COMPARE(::mkdir(drive.c_str(), 0700), 0);
        {
            RecoveryFolder recovery(*owner, profile);
            NT_COMPARE(recovery.choose(drive.string()), std::string());
            NT_VERIFY(nt::waitFor([&] { return nj::getBool(recovery.status(), "current"); }, 15000));
        }
        auto choice = savedChoice();
        const auto whole = nj::dumpJsonSafe(choice).size();
        auto small = choice;
        small.erase("files");
        const auto files = whole - nj::dumpJsonSafe(small).size();
        small["padding"] = std::string(65536 - whole + files / 2, 'x');
        saveChoice(small);
        ignoreGenre("skiffle");
        for (int start = 0; start < 2; ++start) {
            RecoveryFolder recovery(*owner, profile);
            NT_COMPARE(nj::getString(recovery.status(), "decision"), std::string("enabled"));
            NT_COMPARE(copiesWithin(recovery, 60), 1);
            NT_VERIFY(nj::getBool(recovery.status(), "current"));
            NT_VERIFY(fs::file_size(choiceFile()) <= 65536);
        }
    }

    // A failed copy waits. The computer sleeps, and the clock of the timer stands still.
    void waitsNoLongerThanPlannedAfterASleep()
    {
        const auto drive = root / "sleep";
        NT_COMPARE(::mkdir(drive.c_str(), 0700), 0);
        NT_COMPARE(::setenv("DBUS_SYSTEM_BUS_ADDRESS", std::getenv("DBUS_SESSION_BUS_ADDRESS"), 1), 0);
        sd_bus *manager = nullptr;
        NT_VERIFY(sd_bus_open_user(&manager) >= 0);
        const std::unique_ptr<sd_bus, decltype(&sd_bus_flush_close_unref)> closed(manager, sd_bus_flush_close_unref);
        NT_VERIFY(sd_bus_request_name(manager, "org.freedesktop.login1", 0) >= 0);
        RecoveryFolder recovery(*owner, profile);
        NT_COMPARE(recovery.choose(drive.string()), std::string());
        NT_VERIFY(nt::waitFor([&] { return nj::getBool(recovery.status(), "current"); }, 15000));
        readable(drive, false);
        recovery.retry();
        NT_COMPARE(copiesWithin(recovery, 600), 3); // At once, after 1 and after 5 minutes. The fourth waits half an hour.
        wallSeconds += 8 * 3600;
        NT_VERIFY(sd_bus_emit_signal(manager, "/org/freedesktop/login1", "org.freedesktop.login1.Manager",
            "PrepareForSleep", "b", 0) >= 0);
        NT_VERIFY(sd_bus_flush(manager) >= 0);
        NT_COMPARE(copiesWithin(recovery, 30), 1);
        readable(drive, true);
    }

    // The wait of a minute stays a minute, whatever the clock says at the next starts.
    void waitsNoLongerThanPlannedAfterAClockChange()
    {
        const auto drive = root / "clock";
        NT_COMPARE(::mkdir(drive.c_str(), 0700), 0);
        {
            RecoveryFolder recovery(*owner, profile);
            NT_COMPARE(recovery.choose(drive.string()), std::string());
            NT_VERIFY(nt::waitFor([&] { return nj::getBool(recovery.status(), "current"); }, 15000));
        }
        readable(drive, false);
        {
            RecoveryFolder recovery(*owner, profile);
            NT_COMPARE(copiesWithin(recovery, 30), 1);
        }
        wallSeconds -= 2 * 86400;
        {
            RecoveryFolder recovery(*owner, profile);
            NT_COMPARE(copiesWithin(recovery, 30), 0);
        }
        // Half of the minute is over. The next start does not begin it again.
        RecoveryFolder recovery(*owner, profile);
        NT_COMPARE(copiesWithin(recovery, 40), 1);
        readable(drive, true);
    }

    // Copies failed while no window was open. The warning waits for one, also in the next run.
    void keepsTheWarningUntilItIsGiven()
    {
        const auto drive = root / "unheard";
        NT_COMPARE(::mkdir(drive.c_str(), 0700), 0);
        {
            RecoveryFolder recovery(*owner, profile);
            NT_COMPARE(recovery.choose(drive.string()), std::string());
            NT_VERIFY(nt::waitFor([&] { return nj::getBool(recovery.status(), "current"); }, 15000));
            NT_COMPARE(recovery.pendingWarning(), std::string());
        }
        readable(drive, false);
        {
            RecoveryFolder recovery(*owner, profile);
            NT_COMPARE(copiesWithin(recovery, 420), 3);
        }
        for (int start = 0; start < 2; ++start) {
            RecoveryFolder recovery(*owner, profile);
            NT_VERIFY(recovery.pendingWarning().contains("The last good copy is from "));
            if (start == 1) recovery.warningGiven();
        }
        RecoveryFolder recovery(*owner, profile);
        NT_COMPARE(recovery.pendingWarning(), std::string());
        wallSeconds -= 30 * 86400;
        NT_VERIFY(!recovery.pendingWarning().empty());
        readable(drive, true);
    }

private:
    static void readable(const fs::path &drive, bool allowed)
    {
        for (const auto &entry : fs::recursive_directory_iterator(drive))
            if (entry.path().extension() == ".mlb") NT_COMPARE(::chmod(entry.path().c_str(), allowed ? 0600 : 0), 0);
    }

    fs::path choiceFile() const { return fs::path(profile.state) / ("recovery-" + owner->identity()->installation + ".json"); }
    nj::Json savedChoice() const { return nj::parseJsonObject(*nt::readFile(choiceFile())).value_or(nj::Json::object()); }
    void saveChoice(const nj::Json &choice) const { NT_VERIFY(nt::writeFile(choiceFile(), nj::dumpJsonSafe(choice))); }

    static CoreResult<CheckpointOutcome> copy(DomainCoordinator &store, const fs::path &folder, CheckpointLimits limits = {},
        std::optional<CheckpointKnown> known = {})
    {
        std::optional<CoreResult<CheckpointOutcome>> outcome;
        const auto sent = checkpoint(store, store.aliveToken(), folder, CheckpointMode::Rollover,
            [&](CoreResult<CheckpointOutcome> result) { outcome = std::move(result); }, limits, {}, {}, std::move(known));
        NT_VERIFY2(sent.has_value(), sent ? "" : sent.error().detail);
        NT_VERIFY(nt::waitFor([&] { return outcome.has_value(); }, 20000));
        return std::move(*outcome);
    }

    void ignoreGenre(const std::string &genre)
    {
        bool done = false;
        NT_VERIFY(owner->submit(owner->aliveToken(), EditIgnoredRadioGenre{genre, true, false},
            [&](auto result) { NT_VERIFY(result.has_value()); done = true; }).has_value());
        NT_VERIFY(nt::waitFor([&] { return done; }, 10000));
    }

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
