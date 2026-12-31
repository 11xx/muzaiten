#include "app/RuntimeMain.h"

#include "app/AppPaths.h"
#include "app/LegacySource.h"
#include "app/LibraryStart.h"
#include "app/ProfileArguments.h"
#include "app/ShutdownSignalGuard.h"
#include "app/StartupStorage.h"
#include "app/StoreGeneration.h"
#include "core/AllocatorTuning.h"
#include "core/ConsoleWriter.h"
#include "core/PlaybackTiming.h"
#include "core/StartupTiming.h"
#include "core/TimingHistory.h"
#include "core/Track.h"
#include "core/Version.h"
#include "ipc/IpcServer.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Log.h"
#include "native/ScopeGuard.h"
#include "native/Signal.h"
#include "native/ThreadPool.h"
#include "native/Utf8.h"
#include "playback/GStreamerInit.h"
#include "runtime/ArtworkTelemetry.h"
#include "runtime/RuntimeHost.h"
#include "scanner/TagReader.h"

#include <taglib/tdebuglistener.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using namespace std::chrono;

class TagLibDebugListener final : public TagLib::DebugListener {
public:
    explicit TagLibDebugListener(bool verbose)
        : m_verbose(verbose)
    {
    }

    void printMessage(const TagLib::String &msg) override
    {
        if (!m_verbose) {
            return;
        }
        std::string line = std::format("TagLib: {}", muzaiten::native::trimUnicode(msg.to8Bit(true)));
        const std::string file = TagReader::currentScanFile();
        if (!file.empty()) {
            line += std::format("  [while reading {}]", file);
        }
        muzaiten::native::logWarn(line);
    }

private:
    bool m_verbose = false;
};

void configureLogging(bool verbose)
{
    if (verbose) {
        muzaiten::native::setLogFilterRules("muzaiten.*.debug=true\nmuzaiten.*.info=true");
    } else {
        muzaiten::native::setLogFilterRules("muzaiten.*.debug=false\nmuzaiten.*.info=false");
    }
    static auto *tagLibListener = new TagLibDebugListener(verbose);
    TagLib::setDebugListener(tagLibListener);
}

StartupTiming::Clock::time_point processStart(StartupTiming::Clock::time_point mainEntry)
{
    const auto text = muzaiten::native::readFileText("/proc/self/stat");
    if (!text) return {};
    const auto paren = text->rfind(')');
    if (paren == std::string::npos || paren + 2 >= text->size()) return {};
    const auto fields = muzaiten::native::split(std::string_view(*text).substr(paren + 2), ' ');
    if (fields.size() <= 19) return {};
    std::int64_t ticks = 0;
    const auto &f = fields[19];
    const auto [ptr, ec] = std::from_chars(f.data(), f.data() + f.size(), ticks, 10);
    const bool ok = (ec == std::errc{} && ptr == f.data() + f.size());
    const auto hz = sysconf(_SC_CLK_TCK);
    timespec boot{};
    if (!ok || hz <= 0 || clock_gettime(CLOCK_BOOTTIME, &boot) != 0) return {};
    const auto now = StartupTiming::Clock::now();
    const auto age = seconds(boot.tv_sec) + nanoseconds(boot.tv_nsec)
        - seconds(ticks / hz) - nanoseconds((ticks % hz) * 1'000'000'000 / hz);
    return std::min(mainEntry, now - age);
}

void printRuntimeHelp(const char *programName)
{
    std::printf("Usage: %s [options]\n"
                "Standalone headless Muzaiten audio and library runtime\n\n"
                "Options:\n"
                "  -h, --help         Displays help on commandline options.\n"
                "  -v, --version      Displays version information.\n"
                "  --verbose          Enable verbose debug logging.\n"
                "  --debug-telemetry  Enable opt-in Tier A artwork provenance JSONL telemetry.\n"
                "  --check-storage    Inspect storage paths and formats as JSON, without starting services.\n"
                "  --startup-probe    Measure runtime startup, print JSON phases, and exit after readiness.\n"
                "  --json             Print probe output as JSON.\n",
                programName != nullptr ? programName : "muzaiten-runtime");
    for (const auto &spec : ProfileArguments::sharedOptions) {
        if (spec.takesValue) {
            std::printf("  %.*s <path>  %s\n", static_cast<int>(spec.name.size()), spec.name.data(), spec.description);
        } else {
            std::printf("  %.*s         %s\n", static_cast<int>(spec.name.size()), spec.name.data(), spec.description);
        }
    }
}

bool enableTrace()
{
    const int output = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3);
    const int sink = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (output < 0 || sink < 0 || dup2(sink, STDERR_FILENO) < 0) {
        if (output >= 0) close(output);
        if (sink >= 0) close(sink);
        std::fputs("startup timing_output 0.000 0\n", stderr);
        return false;
    }
    close(sink);
    StartupTiming::descriptor = output;
    PlaybackTiming::descriptor = output;
    StartupTiming::enabled = true;
    return true;
}

void startTiming(StartupTiming::Clock::time_point mainEntry)
{
    StartupTiming::observe = [](const char *phase, std::int64_t us, bool ok) {
        TimingHistory::instance().startup(phase, us, ok);
    };
    PlaybackTiming::collecting = true;
    bool valid = false;
    std::int64_t ns = 0;
    if (const char *env = std::getenv("MUZAITEN_START_NS"); env != nullptr && env[0] != '\0') {
        const std::string_view sv(env);
        const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), ns, 10);
        valid = (ec == std::errc{} && ptr == sv.data() + sv.size());
    }
    ::unsetenv("MUZAITEN_START_NS");
    const StartupTiming::Clock::time_point supplied{nanoseconds(ns)};
    const auto origin = valid && ns > 0 && supplied <= mainEntry ? supplied : processStart(mainEntry);
    const bool known = origin != StartupTiming::Clock::time_point{};
    StartupTiming::origin = known ? origin : mainEntry;
    StartupTiming::print("exec_origin", StartupTiming::Clock::duration::zero(), known);
    StartupTiming::print("main", mainEntry - StartupTiming::origin, true);
}

} // namespace

int runMuzaitenRuntime(int argc, char *argv[])
{
    const auto mainEntry = StartupTiming::Clock::now();
    // The desktop that started this player. It can end at any time from here.
    const pid_t parent = ::getppid();
    if (const char *timing = std::getenv("MUZAITEN_STARTUP_TIMING");
        timing != nullptr && std::string_view(timing) == "1" && !enableTrace()) {
        return 1;
    }
    startTiming(mainEntry);
    muzaiten::AllocatorTuning::configureProcess();

    const std::vector<std::string> arguments(argv + 1, argv + argc);
    ProfileArguments::Selection profile;
    if (!profile.parse(argc, argv, false) || !profile.apply()) return 2;
    int kept = 1;
    for (int i = 1; i < argc; ++i) {
        if (!profile.consumed[static_cast<size_t>(i)]) argv[kept++] = argv[i];
    }
    argv[kept] = nullptr;
    argc = kept;

    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);

    bool desktopChild = false;
    bool optVerbose = false;
    bool optDebugTelemetry = false;
    bool optCheckStorage = false;
    bool optStartupProbe = false;
    bool optNoUpgrade = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "-h" || arg == "--help" || arg == "--help-all") {
            printRuntimeHelp(argv[0]);
            return 0;
        }
        if (arg == "-v" || arg == "--version") {
            std::printf("muzaiten-runtime %s\n", muzaiten::buildVersion);
            return 0;
        }
        if (arg == "--verbose") {
            optVerbose = true;
        } else if (arg == "--debug-telemetry") {
            optDebugTelemetry = true;
        } else if (arg == "--desktop-child") {
            desktopChild = true;
        } else if (arg == "--check-storage") {
            optCheckStorage = true;
        } else if (arg == "--startup-probe") {
            optStartupProbe = true;
        } else if (arg == "--no-upgrade") {
            // A desktop that only measures its start.
            optNoUpgrade = true;
        } else if (arg == "--json") {
            // Accepted for compatibility with startup-probe callers.
        } else if (arg.starts_with('-')) {
            std::fprintf(stderr, "Unknown option '%.*s'.\n", static_cast<int>(arg.size()), arg.data());
            return 1;
        }
    }

    const bool verbose = optVerbose || std::getenv("MUZAITEN_VERBOSE") != nullptr;
    configureLogging(verbose);
    muzaiten::runtime::ArtworkTelemetry::setProcessDebugTelemetryEnabled(optDebugTelemetry);

    const bool checkStorage = optCheckStorage;
    const bool startupProbe = optStartupProbe;
    StartupTiming::mark("application_constructed");

    int exitCode = 0;
    try {
        IpcServer::ProfileLock profileLock;
        const auto own = [&](const std::string &stateDir) {
            // The socket can disappear before the previous owner finishes closing its stores.
            const auto deadline = steady_clock::now() + 10s;
            while (!profileLock.acquire(stateDir)) {
                if (desktopChild && steady_clock::now() < deadline) {
                    std::this_thread::sleep_for(100ms);
                    continue;
                }
                const std::string msg =
                    "Cannot own this profile. Another instance or maintenance operation may own it.";
                if (startupProbe) {
                    const muzaiten::native::Json report{
                        {"ok", false},
                        {"error", msg},
                        {"phases", TimingHistory::instance().timeline()},
                    };
                    muzaiten::core::ConsoleWriter(stdout) << muzaiten::native::dumpJson(report) << '\n';
                }
                muzaiten::core::ConsoleWriter(stderr) << msg << '\n';
                StartupTiming::mark("runtime_exit", false);
                return false;
            }
            return true;
        };
        muzaiten::native::Json libraryNotice;
        std::optional<StoreGeneration> opened;
        // One guard for the whole life of the player. A signal that finds no
        // stop to call waits in the guard until the loop runs again.
        std::function<void()> onSignal;
        std::optional<ShutdownSignalGuard> signals;
        const auto guardSignals = [&] { signals.emplace([&onSignal] { if (onSignal) onSignal(); }); };
        if (!checkStorage && StoreGeneration::coreRequested()) {
            // One owner from the first look at the older library to the end of the player.
            const auto home = AppPaths::resolveProfile();
            StoreGeneration::checkCoreStart(home);
            if (!own(AppPaths::stateDir(home, true))) return 1;
            guardSignals();
            opened = LibraryStart::open(loop, {home, desktopChild, startupProbe || optNoUpgrade, arguments, onSignal}, libraryNotice);
            if (!opened) {
                StartupTiming::mark("runtime_exit");
                return 0;
            }
        } else {
            if (!checkStorage) StoreGeneration::createIfRequested();
            opened = StoreGeneration::process();
        }
        const auto &generation = *opened;
        StartupTiming::mark("generation_selected");

        if (checkStorage) {
            const auto health = StartupStorage::inspect(generation, !generation.selectedHistory());
            muzaiten::core::ConsoleWriter(stdout) << muzaiten::native::dumpJson(health.json()) << '\n';
            exitCode = health.ok() ? 0 : 2;
            StartupTiming::mark("runtime_exit", exitCode == 0);
            return exitCode;
        }

        if (!profileLock.isHeld() && !own(AppPaths::stateDir(generation.profile(), true))) return 1;

        // The library opens either way. An adoption left unsettled keeps
        // depending on its place on disk, and the next start tries again.
        const auto unsettled = [](std::string_view path, std::string_view reason) {
            muzaiten::core::ConsoleWriter(stderr) << "Cannot settle the adopted library: " << reason
                                                  << " (" << path << ")\n";
        };
        try {
            LegacySource::settleAdoption(generation);
        } catch (const StoreGeneration::Refusal &failure) {
            unsettled(failure.path, failure.what());
        } catch (const StartupStorage::Failure &failure) {
            unsettled({}, failure.what());
        }

        int result = 0;
        int loopExitCode = 0;
        bool quitting = false;
        bool poolStopping = false;
        std::jthread poolDrainThread;
        muzaiten::native::Json probeResult = muzaiten::native::Json::object();
        muzaiten::native::AliveGuard alive;
        std::vector<muzaiten::native::ScopedConnection> conns;

        RuntimeHost host;
        muzaiten::native::NativeTimer shutdownTimer(loop);
        shutdownTimer.setSingleShot(true);
        shutdownTimer.setInterval(8000);
        shutdownTimer.onTimeout([&result] {
            const int failure = result == 0 ? 1 : result;
            StartupTiming::mark("runtime_exit", false);
            std::_Exit(failure);
        });

        muzaiten::native::NativeTimer probeTimeout(loop);
        probeTimeout.setSingleShot(true);
        probeTimeout.setInterval(30000);

        const auto requestShutdown = [&quitting, &shutdownTimer, &probeTimeout, &host] {
            if (quitting) return;
            quitting = true;
            probeTimeout.stop();
            StartupTiming::mark("shutdown_requested");
            shutdownTimer.start();
            host.shutdown();
        };

        // Parent death must not repeat a SIGTERM whose handler has already reset.
        // Keep the bootstrap signal until the event loop can observe the parent.
        int parentFd = -1;
#ifdef SYS_pidfd_open
        if (desktopChild) parentFd = static_cast<int>(::syscall(SYS_pidfd_open, parent, 0u));
        if (parentFd >= 0 && ::getppid() != parent) {
            ::close(parentFd); // The number may name another process by now. The poll below ends the player.
            parentFd = -1;
        }
#endif
        const auto closeParent = muzaiten::native::makeScopeGuard([&loop, parentFd] {
            if (parentFd >= 0) {
                loop.removeFd(parentFd);
                ::close(parentFd);
            }
        });
        muzaiten::native::NativeTimer parentPoll(loop);
        if (desktopChild) {
            if (parentFd < 0 || !loop.addFd(parentFd, EPOLLIN | EPOLLONESHOT, [&requestShutdown](uint32_t) {
                    requestShutdown();
                })) {
                parentPoll.onTimeout([parent, &requestShutdown] {
                    if (::getppid() != parent) requestShutdown();
                });
                parentPoll.start(500);
            }
            if (::prctl(PR_SET_PDEATHSIG, 0) != 0) return 1;
        }

        onSignal = requestShutdown;
        if (!signals) guardSignals();
        const auto endSignals = muzaiten::native::makeScopeGuard([&signals] { signals.reset(); });

        conns.push_back(host.quitRequested.connectScoped(alive.token(), requestShutdown));
        conns.push_back(host.environmentReady.connectScoped(alive.token(), [](const RuntimeEnvironment &env) {
            muzaiten::core::ConsoleWriter errors(stderr);
            for (const auto &warning : env.storageWarnings) {
                errors << warning << '\n';
            }
        }));
        conns.push_back(host.startupFailed.connectScoped(alive.token(),
            [&result, &probeResult, startupProbe, &requestShutdown](const StartupStorage::Report &report) {
                muzaiten::core::ConsoleWriter(stderr) << muzaiten::native::dumpJson(report.json()) << '\n';
                StartupTiming::mark("runtime_ready", false);
                result = 2;
                if (startupProbe && probeResult.empty()) {
                    probeResult = muzaiten::native::Json{
                        {"ok", false},
                        {"error", report.summary()},
                        {"phases", TimingHistory::instance().timeline()},
                    };
                }
                requestShutdown();
            }));
        conns.push_back(host.ready.connectScoped(alive.token(),
            [startupProbe, &probeResult, &probeTimeout, &requestShutdown, &loop, &quitting] {
                if (!startupProbe) {
                    loop.scheduleAfter(milliseconds(100), [&quitting] {
                        if (!quitting) GStreamerInit::begin();
                    });
                    return;
                }
                probeTimeout.stop();
                probeResult = muzaiten::native::Json{
                    {"ok", true},
                    {"phases", TimingHistory::instance().timeline()},
                };
                requestShutdown();
            }));
        conns.push_back(host.stopped.connectScoped(alive.token(),
            [&loop, &host, &shutdownTimer, &result, &loopExitCode, &poolStopping, &poolDrainThread, tok = alive.token()](bool clean) {
                if (!host.isDrained()) {
                    const int failure = result == 0 ? 1 : result;
                    StartupTiming::mark("runtime_exit", false);
                    std::_Exit(failure);
                }
                if (poolStopping) return;
                poolStopping = true;
                poolDrainThread = std::jthread([&loop, &shutdownTimer, &result, &loopExitCode, clean, tok] {
                    muzaiten::native::ThreadPool::global().waitForIdle();
                    muzaiten::native::ThreadPool::global().waitForIdle();
                    loop.post([&loop, &shutdownTimer, &result, &loopExitCode, clean, tok] {
                        if (!tok) return;
                        shutdownTimer.stop();
                        loopExitCode = clean ? result : (result == 0 ? 1 : result);
                        loop.quit();
                    });
                });
            }));

        if (startupProbe) {
            probeTimeout.onTimeout([&probeResult, &result, &requestShutdown] {
                if (probeResult.empty()) {
                    probeResult = muzaiten::native::Json{
                        {"ok", false},
                        {"error", "Startup readiness timed out"},
                        {"phases", TimingHistory::instance().timeline()},
                    };
                }
                result = 1;
                requestShutdown();
            });
            probeTimeout.start();
        }

        host.setLibraryNotice(std::move(libraryNotice));
        host.start(generation);
        StartupTiming::mark("event_loop_start");
        loop.run();
        if (poolDrainThread.joinable()) {
            poolDrainThread.join();
        }
        exitCode = loopExitCode;
        if (startupProbe) {
            if (probeResult.empty()) {
                probeResult = muzaiten::native::Json{
                    {"ok", false},
                    {"error", "Startup ended before readiness"},
                    {"phases", TimingHistory::instance().timeline()},
                };
            }
            if (exitCode != 0) {
                probeResult["ok"] = false;
            }
            muzaiten::core::ConsoleWriter(stdout) << muzaiten::native::dumpJson(probeResult) << '\n';
        }
        profileLock.release();
    } catch (const StoreGeneration::Refusal &failure) {
        StartupTiming::mark("generation_selected", false);
        const StartupStorage::Report report{
            {{"generation", failure.path, std::string(failure.what()), true}},
            "selection",
        };
        muzaiten::core::ConsoleWriter(checkStorage ? stdout : stderr)
            << muzaiten::native::dumpJson(report.json()) << '\n';
        exitCode = 2;
    }

    StartupTiming::mark("runtime_exit", exitCode == 0);
    return exitCode;
}
