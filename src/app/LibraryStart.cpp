#include "app/LibraryStart.h"

#include "app/LegacyReturn.h"
#include "app/LegacyUpgrade.h"
#include "app/StartupStorage.h"
#include "core/ConsoleWriter.h"
#include "core/Version.h"
#include "domain/LegacyConstants.h"
#include "ipc/IpcServer.h"
#include "ipc/IpcSocket.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <sys/prctl.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace LibraryStart {

namespace {

using namespace std::chrono_literals;
using LegacyUpgrade::Outcome;
using LegacyUpgrade::Phase;
using LegacyUpgrade::Status;
using muzaiten::native::Json;

constexpr auto upgrading = "The library is being upgraded. Try again when it is ready.";

// A pair may hold the listener's changes, or the older databases may not be
// whole. No library opens then without a decision.
bool staysClosed(const Outcome &outcome)
{
    constexpr std::array reasons{"unproven-switch", "damaged-selection", "interrupted-return", "reviewed-adoption"};
    return outcome.status == Status::Refused && std::ranges::contains(reasons, outcome.reason);
}

LegacyUpgrade::Options lookOnly(const AppPaths::Profile &profile)
{
    LegacyUpgrade::Options look{profile};
    look.checkOnly = look.instanceOwned = true;
    return look;
}

// A selected library opens as it is, so that its start costs nothing more. Only
// what an upgrade or a return left unfinished beside it needs a look.
bool needsUpgradeRun(const AppPaths::Profile &profile)
{
    const auto present = [](const std::filesystem::path &path) {
        std::error_code error;
        return std::filesystem::symlink_status(path, error).type() != std::filesystem::file_type::not_found;
    };
    const std::filesystem::path data(profile.data);
    if (!present(data / "generations/selected.cbor"))
        return StoreGeneration::holdsOlderStores(profile) || present(data / "generations" / muzaiten::domain::legacyAdoptionName);
    return present(data / "legacy-upgrade/state.json") || LegacyReturn::interrupted(profile);
}

// Everything but the worker belongs to the thread that runs the loop. The
// worker reads m_stopping and writes m_progress.
class Start {
public:
    Start(muzaiten::native::EventLoop &loop, const Options &options)
        : m_loop(loop), m_options(options), m_server(&loop), m_watchdog(loop)
    {
        // A stop in the middle of a long write ends like a kill, which every
        // step of the upgrade allows for.
        m_watchdog.setSingleShot(true);
        m_watchdog.setInterval(8000);
        m_watchdog.onTimeout([] { std::_Exit(1); });
        m_options.onSignal = [this] { stop(); };
        m_server.setHandler([this](const std::string &command, const Json &args) { return answer(command, args); });
    }

    ~Start()
    {
        m_options.onSignal = nullptr;
        for (const auto &reply : m_stopReplies)
            reply(Json{{"requested", true}, {"drained", true}, {"clean", true}, {"exit_code", 0}, {"pid", pid()}});
    }

    // Also sees a request that arrived while the loop was not running.
    bool stopping()
    {
        m_loop.runOnce(0);
        return m_stopping;
    }

    Outcome upgrade()
    {
        listen();
        Outcome outcome;
        std::jthread worker([&] {
            outcome = attempt();
            m_loop.post([this] { m_loop.quit(); });
        });
        m_loop.run();
        worker.join();
        return outcome;
    }

    // Shows why nothing opens until the player has to quit. Returns true when
    // the listener chose the older library.
    bool explain(const std::string &reason, const std::string &detail, bool older)
    {
        if (stopping()) return false;
        m_closed = Json{{"state", "closed"}, {"reason", reason}, {"detail", detail}, {"older_library", older}};
        listen();
        m_loop.run();
        if (!m_olderChosen) return false;
        // The player that follows has no memory of a signal, so from here one ends this process at once.
        (void)::signal(SIGTERM, SIG_DFL);
        (void)::signal(SIGINT, SIG_DFL);
        // A stop that came with the choice wins.
        return !stopping();
    }

private:
    muzaiten::native::EventLoop &m_loop;
    const Options &m_options;
    IpcServer m_server;
    muzaiten::native::NativeTimer m_watchdog;
    std::vector<IpcServer::Reply> m_stopReplies;
    Json m_closed;
    bool m_olderChosen = false;
    std::atomic<bool> m_stopping = false;
    std::mutex m_mutex;
    struct {
        Phase phase = Phase::Check;
        std::uint64_t done = 0, total = 0;
    } m_progress;

    static std::int64_t pid() { return ::getpid(); }

    void listen()
    {
        if (!m_server.serverPath().empty()) return;
        if (!m_server.listenForRuntime(AppPaths::stateDir(m_options.profile, false)))
            muzaiten::core::ConsoleWriter(stderr) << "Cannot answer on the socket yet: " << m_server.lastError() << '\n';
    }

    void stop()
    {
        if (m_stopping.exchange(true)) return;
        // The end of the window must not repeat a signal whose handler is used up.
        (void)::prctl(PR_SET_PDEATHSIG, 0);
        m_watchdog.start();
        if (!m_closed.empty()) m_loop.quit();
    }

    // A short look by another program, or a window that is just closing, holds
    // the profile for a moment. Nothing was written when a run ends as busy.
    Outcome attempt()
    {
        LegacyUpgrade::Options run{m_options.profile};
        run.instanceOwned = true;
        run.progress = [this](Phase phase, std::uint64_t done, std::uint64_t total) {
            const std::lock_guard lock(m_mutex);
            m_progress = {phase, done, total};
        };
        run.stopped = [this] { return m_stopping.load(); };
        try {
            for (const auto deadline = std::chrono::steady_clock::now() + 10s;;) {
                auto outcome = LegacyUpgrade::run(run);
                if (outcome.status != Status::Refused || outcome.reason != "busy" || m_stopping
                    || std::chrono::steady_clock::now() >= deadline)
                    return outcome;
                std::this_thread::sleep_for(100ms);
            }
        } catch (const std::exception &error) {
            Outcome outcome;
            outcome.reason = "unexpected";
            outcome.detail = error.what();
            return outcome;
        }
    }

    Json state()
    {
        if (!m_closed.empty()) return m_closed;
        const std::lock_guard lock(m_mutex);
        return Json{{"state", "running"}, {"phase", std::string(LegacyUpgrade::phaseName(m_progress.phase))},
            {"done", m_progress.done}, {"total", m_progress.total}};
    }

    Json answer(const std::string &command, const Json &args)
    {
        if (command == "runtime-info") {
            return Json{{"pid", pid()}, {"headless", true}, {"version", std::string(muzaiten::buildVersion)},
                {"profile", IpcSocket::profileId(AppPaths::stateDir(m_options.profile, false))}, {"generation", ""},
                {"startup_complete", false}, {"runtime_socket", m_server.serverPath()}, {"upgrade", state()}};
        }
        if (command == "runtime-shutdown") {
            if (muzaiten::native::getBool(args, "wait", false))
                if (auto reply = m_server.deferReply()) m_stopReplies.push_back(std::move(reply));
            m_loop.post([this] { stop(); });
            return Json{{"requested", true}, {"pid", pid()}};
        }
        if (command == "library-open-older" && muzaiten::native::getBool(m_closed, "older_library", false)) {
            m_olderChosen = true;
            m_loop.post([this] { m_loop.quit(); });
            return Json{{"requested", true}};
        }
        return Json{{"error", m_closed.empty() ? std::string(upgrading) : muzaiten::native::getString(m_closed, "detail")},
            {"code", m_closed.empty() ? "library-upgrading" : "library-closed"}, {"upgrade", state()}};
    }
};

// Replaces this process, so that nothing it decided about the storage remains.
[[noreturn]] void startOnOlderLibrary(const Options &options)
{
    ::setenv("MUZAITEN_STORE_GENERATION", "legacy", 1);
    std::string name = "muzaiten-runtime";
    auto arguments = options.arguments;
    std::vector<char *> argv{name.data()};
    for (auto &argument : arguments) argv.push_back(argument.data());
    argv.push_back(nullptr);
    ::execv("/proc/self/exe", argv.data());
    throw StoreGeneration::Refusal({}, "Cannot start the player again on the older library");
}

} // namespace

std::optional<StoreGeneration> open(muzaiten::native::EventLoop &loop, const Options &options, Json &notice)
{
    const auto &profile = options.profile;
    std::string reason, detail, path;
    {
        std::optional<Start> start(std::in_place, loop, options);
        try {
            Outcome outcome;
            outcome.status = Status::NothingToUpgrade;
            if (needsUpgradeRun(profile)) {
                outcome = options.probe ? LegacyUpgrade::run(lookOnly(profile)) : start->upgrade();
            }
            if (start->stopping()) return std::nullopt;
            const bool kept = outcome.status == Status::Refused || outcome.status == Status::Failed;
            if (kept) reason = outcome.reason, detail = outcome.detail;
            if (outcome.status == Status::Ready)
                throw StoreGeneration::Refusal(profile.installationPath(),
                    "This library needs an upgrade first, which only an ordinary start of Muzaiten does");
            if (staysClosed(outcome)) throw StoreGeneration::Refusal({}, detail);
            if (!StoreGeneration::holdsOlderStores(profile)) StoreGeneration::createIfRequested();
            auto generation = StoreGeneration::process();
            if (start->stopping()) return std::nullopt;
            if (outcome.status == Status::Upgraded || (kept && !LegacyUpgrade::dismissed(profile, reason)))
                notice = Json{{"state", std::string(LegacyUpgrade::statusName(outcome.status))}, {"reason", reason}, {"detail", detail}};
            if (kept) muzaiten::core::ConsoleWriter(stderr) << "The library was not upgraded: " << detail << '\n';
            return generation;
        } catch (const StoreGeneration::Refusal &refusal) {
            // The sentence of the upgrade says more than that of the selection.
            if (detail.empty()) {
                if (const auto found = LegacyUpgrade::run(lookOnly(profile)); staysClosed(found)) {
                    reason = found.reason;
                    detail = found.detail;
                } else {
                    detail = refusal.what();
                    path = refusal.path;
                }
            }
        } catch (const StartupStorage::Failure &failure) {
            detail = failure.report.summary();
        }
        const bool older = reason != "interrupted-return" && StoreGeneration::olderLibraryOpens(profile);
        if (!options.window || options.probe)
            throw StoreGeneration::Refusal(path, detail + (older && !options.probe
                ? " To open the older library instead, start with MUZAITEN_STORE_GENERATION=legacy." : ""));
        if (!start->explain(reason, path.empty() ? detail : detail + " (" + path + ")", older)) return std::nullopt;
    }
    startOnOlderLibrary(options);
}

} // namespace LibraryStart
