#include "cli/DesktopControlCli.h"

#include "app/StoreGeneration.h"
#include "app/TimingControl.h"
#include "domain/CoreStore.h"
#include "ipc/IpcSocket.h"
#include "native/Deadline.h"
#include "native/Json.h"
#include "native/ScopeGuard.h"
#include "native/Sockets.h"
#include "native/Utf8.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <optional>
#include <poll.h>
#include <string>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#if __has_include(<sys/pidfd.h>)
#include <sys/pidfd.h>
#endif

using muzaiten::native::Json;
namespace nj = muzaiten::native;

namespace {

int printResult(const Json &result, bool json)
{
    const bool ok = nj::getBool(result, "ok", false);
    if (json) {
        std::puts(nj::dumpJsonSafe(result).c_str());
    } else if (!ok) {
        std::fprintf(stderr, "muzaiten: %s\n", nj::getString(result, "error").c_str());
    } else if (nj::findField(result, "phases") != nullptr) {
        for (const auto &row : nj::getArrayOrEmpty(result, "phases")) {
            std::printf("%s %.3f %d\n", nj::getString(row, "phase").c_str(),
                nj::getDouble(row, "ms", 0.0), nj::getBool(row, "ok", false) ? 1 : 0);
        }
    } else if (nj::findField(result, "plays") != nullptr) {
        for (const auto &play : nj::getArrayOrEmpty(result, "plays"))
            for (const auto &row : nj::getArrayOrEmpty(play, "rows")) {
                std::printf("playback %.3f %s %s %s %d\n", nj::getDouble(row, "ms", 0.0),
                    nj::getString(row, "process").c_str(), nj::getString(row, "correlation").c_str(),
                    nj::getString(row, "stage").c_str(), nj::getBool(row, "ok", false) ? 1 : 0);
            }
    } else {
        std::puts(nj::dumpJsonSafe(result, 4).c_str());
    }
    return ok ? 0 : 1;
}

bool validPlaybackReply(const Json &result, const Json &args)
{
    const Json *playsVal = nj::findField(result, "plays");
    if (!playsVal || !playsVal->is_array() || nj::findField(result, "error") != nullptr) return false;
    const auto &plays = *playsVal;
    const auto id = nj::getString(args, "correlation");
    const auto stage = nj::getString(args, "wait");
    if ((!id.empty() || !stage.empty()) && plays.size() != 1) return false;
    if (nj::getBool(args, "last", false) && plays.size() > 1) return false;
    for (const auto &play : plays) {
        if (!play.is_object()) return false;
        const auto correlation = nj::getString(play, "correlation");
        if (correlation.empty() || (!id.empty() && correlation != id)) return false;
        const auto rows = nj::getArrayOrEmpty(play, "rows");
        if (rows.empty()) return false;
        if (!stage.empty() && !TimingControl::reached(rows, "stage", stage,
                                                      TimingControl::hostStage(stage)).value_or(false))
            return false;
    }
    return true;
}

int peerProcess(int socket, pid_t &pid)
{
    ucred peer{};
    socklen_t length = sizeof(peer);
    if (::getsockopt(socket, SOL_SOCKET, SO_PEERCRED, &peer, &length) != 0) return -1;
    pid = peer.pid;
    int fd = -1;
#ifdef SO_PEERPIDFD
    socklen_t size = sizeof(fd);
    if (::getsockopt(socket, SOL_SOCKET, SO_PEERPIDFD, &fd, &size) == 0) return fd;
#endif
#ifdef SYS_pidfd_open
    fd = static_cast<int>(::syscall(SYS_pidfd_open, pid, 0));
#endif
    return fd;
}

std::optional<int> exitStatus(int process, int statFd)
{
    const auto decode = [](int status) {
        return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    };
    // Procfs retains field 52 (the wait status) while the exited process is a zombie.
    // A masked field reads as zero, so only a nonzero value overrides the desktop receipt.
    if (statFd >= 0) {
        std::string record;
        char buf[4096];
        for (;;) {
            const ssize_t n = ::read(statFd, buf, sizeof(buf));
            if (n > 0) {
                record.append(buf, static_cast<std::size_t>(n));
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        const auto paren = record.rfind(')');
        if (paren != std::string::npos && paren + 2 < record.size()) {
            const auto flat = nj::simplified(record.substr(paren + 2));
            const auto fields = nj::split(flat, ' ');
            if (fields.size() > 49 && fields[0] == "Z") {
                int status = 0;
                const auto &f = fields[49];
                const auto [ptr, ec] = std::from_chars(f.data(), f.data() + f.size(), status, 10);
                if (ec == std::errc{} && ptr == f.data() + f.size() && status != 0)
                    return decode(status);
            }
        }
    }
#ifdef PIDFD_GET_INFO
    // After reaping, pidfs can retain the wait status independently of procfs.
    struct pidfd_info info{};
    info.mask = PIDFD_INFO_EXIT;
    if (::ioctl(process, PIDFD_GET_INFO, &info) == 0 && (info.mask & PIDFD_INFO_EXIT)) return decode(info.exit_code);
#else
    (void)process;
#endif
    return {};
}

std::string takeFirst(std::vector<std::string> &v)
{
    std::string out = std::move(v.front());
    v.erase(v.begin());
    return out;
}

} // namespace

std::string connectToDesktopOwner(muzaiten::native::UnixClientSocket &socket, const std::string &stateDir,
                                  const muzaiten::native::Deadline &deadline, bool wait)
{
    const std::string encodedPath = IpcSocket::controlPath(stateDir);
    std::string socketError;
    if (!IpcSocket::validateSocketPath(encodedPath, &socketError)) return socketError;
    int inotifyFd = -1;
    const auto closeInotify = muzaiten::native::makeScopeGuard([&] {
        if (inotifyFd >= 0) ::close(inotifyFd);
    });
    if (wait) {
        if (!IpcSocket::ensureSocketDirectory(encodedPath, &socketError)) return socketError;
        std::error_code ec;
        const auto watchDir = std::filesystem::absolute(std::filesystem::path(encodedPath), ec).parent_path();
        inotifyFd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (inotifyFd >= 0) {
            constexpr uint32_t kDirMask = IN_CREATE | IN_MOVED_TO | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF;
            if (::inotify_add_watch(inotifyFd, watchDir.c_str(), kDirMask) < 0) {
                ::close(inotifyFd);
                inotifyFd = -1;
            }
        }
    }
    for (;;) {
        if (socket.connect(encodedPath, static_cast<int>(deadline.remainingTimeMs()))) return {};
        if (!wait) return "No running desktop owns this profile";
        const auto remaining = deadline.remainingTimeMs();
        if (deadline.hasExpired() || remaining <= 0) return "Timed out waiting for the profile owner";
        if (inotifyFd < 0) return "The profile runtime directory is unavailable";
        // bind creates the socket path, but listen generates no inotify
        // event. A refused connection can become ready without a path change.
        const bool refused = socket.lastError() == nj::SocketError::Refused;
        socket.close();
        pollfd pfd{inotifyFd, POLLIN, 0};
        int ready = 0;
        do {
            const int left = static_cast<int>(deadline.remainingTimeMs());
            if (left <= 0) return "Timed out waiting for the profile owner";
            ready = ::poll(&pfd, 1, refused ? std::min(left, 25) : left);
        } while (ready < 0 && errno == EINTR);
        if (ready == 0 && refused && !deadline.hasExpired()) continue;
        if (ready <= 0) return "Timed out waiting for the profile owner";
        alignas(struct inotify_event) char buf[4096];
        for (;;) {
            const ssize_t n = ::read(inotifyFd, buf, sizeof(buf));
            if (n > 0) continue;
            if (n < 0 && errno == EINTR) continue;
            break;
        }
    }
}

std::optional<Json> runtimeWithoutLibrary()
{
    muzaiten::native::UnixClientSocket socket;
    if (!socket.connect(IpcSocket::serverPath(AppPaths::stateDir(AppPaths::resolveProfile(), false)), 250)
        || !socket.writeAll("{\"command\":\"runtime-info\"}\n", 1000)) return std::nullopt;
    const auto line = socket.readLine(1024 * 1024, 1000);
    if (!line) return std::nullopt;
    const auto info = nj::parseJsonObject(*line);
    if (!info || nj::getBool(*info, "startup_complete", true)) return std::nullopt;
    auto upgrade = nj::getObjectOrEmpty(*info, "upgrade");
    const auto state = nj::getString(upgrade, "state");
    if (state != "running" && state != "closed") return std::nullopt;
    return upgrade;
}

int runDesktopControlCli(const std::string &command, std::vector<std::string> arguments, bool json)
{
    const bool quit = command == "quit";
    if (quit && arguments.size() == 1 && (arguments.front() == "--help" || arguments.front() == "-h")) {
        std::puts("Usage: muzaiten quit [--wait] [--force] [--timeout MS] [--json]\n"
                  "Close this profile's window and stop its own player. --wait waits for exit.\n"
                  "--force also stops standalone players and waits for exit. It asks first (default 5000 ms),\n"
                  "then allows 8500 ms after SIGTERM and 1000 ms after SIGKILL. Recent changes may be lost.");
        return 0;
    }
    bool force = false;
    bool parsedOptions = false;
    const auto report = [&](Json &&result) {
        if (quit && parsedOptions && !force && !nj::getBool(result, "ok"))
            result["error"] = nj::getString(result, "error") + ". Try muzaiten quit --force";
        return printResult(result, json);
    };
    const auto fail = [&](std::string_view message) {
        return report(Json{{"ok", false}, {"error", std::string(message)}});
    };
    const bool playback = command == "playback-timing";
    const bool navigation = command == "navigate";
    const bool phaseWait = playback || command == "startup";
    bool wait = false;
    int timeout = 5000;
    Json args = Json::object();
    if (navigation) {
        if (arguments.empty() || arguments.front().starts_with("--")) return fail("navigate needs a target");
        args["target"] = takeFirst(arguments);
    }
    while (!arguments.empty()) {
        const auto flag = takeFirst(arguments);
        if (quit && flag == "--force" && !force) {
            force = true;
        } else if (flag == "--wait" && !wait) {
            wait = true;
            if (phaseWait) {
                if (arguments.empty() || arguments.front().empty() || arguments.front().starts_with("--"))
                    return fail("--wait needs a stage or phase name");
                args["wait"] = takeFirst(arguments);
            } else {
                args["wait"] = true;
            }
        } else if (flag == "--timeout" && !arguments.empty()) {
            const auto raw = takeFirst(arguments);
            int parsed = 0;
            const auto [ptr, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), parsed, 10);
            if (ec != std::errc{} || ptr != raw.data() + raw.size() || parsed < 0 || parsed > 3600000)
                return fail("Timeout must be 0 to 3600000 ms");
            timeout = parsed;
        } else if (playback && flag == "--correlation" && !arguments.empty()
            && nj::findField(args, "last") == nullptr && nj::findField(args, "correlation") == nullptr) {
            const auto id = takeFirst(arguments);
            std::uint64_t attemptNum = 0;
            bool validId = id.starts_with("attempt-") && id.size() > 8;
            if (validId) {
                const auto [ptr, ec] = std::from_chars(id.data() + 8, id.data() + id.size(), attemptNum, 10);
                validId = (ec == std::errc{} && ptr == id.data() + id.size() && attemptNum != 0);
            }
            if (!validId) return fail("Expected an attempt ID");
            args["correlation"] = id;
        } else if (playback && flag == "--last" && nj::findField(args, "correlation") == nullptr
            && nj::findField(args, "last") == nullptr) {
            args["last"] = true;
        } else {
            return fail("Invalid desktop control arguments");
        }
    }
    parsedOptions = true;
    if (command == "ui-state" && (wait || timeout != 5000)) return fail("ui state takes no options");
    muzaiten::native::Deadline deadline(timeout);
    std::string stateDir;
    try {
        const auto generation = StoreGeneration::process();
        if (const auto core = generation.selectedCore())
            args["store_generation"] = core->generationId().text();
        stateDir = AppPaths::stateDir(generation.profile(), false);
    } catch (const StoreGeneration::Refusal &refusal) {
        // Neither the window nor a stop needs the library that is being prepared.
        if (runtimeWithoutLibrary()) stateDir = AppPaths::stateDir(AppPaths::resolveProfile(), false);
        else if (!quit) throw;
        else return fail(refusal.what());
    }
    muzaiten::native::UnixClientSocket socket;
    if (force) return forceQuitProfile(stateDir, nj::getString(args, "store_generation"), timeout, json);
    const bool awaitOwner = wait && (command == "instance" || command == "startup");
    if (playback) {
        args["profile"] = IpcSocket::profileId(stateDir);
        const std::string encodedServer = IpcSocket::serverPath(stateDir);
        if (!socket.connect(encodedServer, static_cast<int>(deadline.remainingTimeMs())))
            return fail("No running runtime owns this profile");
    } else if (const auto error = connectToDesktopOwner(socket, stateDir, deadline, awaitOwner); !error.empty()) {
        return fail(error);
    }
    int statFd = -1;
    pid_t pid = 0;
    int process = -1;
    const auto closeFds = muzaiten::native::makeScopeGuard([&] {
        if (statFd >= 0) ::close(statFd);
        if (process >= 0) ::close(process);
    });
    if (command == "quit" && wait) {
        process = peerProcess(socket.fd(), pid);
        if (process < 0) return fail("Could not identify the desktop process");
        const std::string statPath = "/proc/" + std::to_string(pid) + "/stat";
        statFd = ::open(statPath.c_str(), O_RDONLY | O_CLOEXEC);
        if (statFd >= 0) {
            pollfd alive{process, POLLIN, 0};
            if (::poll(&alive, 1, 0) != 0) {
                ::close(statFd);
                statFd = -1;
            }
        }
    }
    args["timeout_ms"] = static_cast<int64_t>(deadline.remainingTimeMs());
    const Json request{{"command", command}, {"args", args}};
    const std::string encodedRequest = nj::dumpJsonSafe(request) + '\n';
    (void)socket.writeAll(encodedRequest, static_cast<int>(deadline.remainingTimeMs()));
    const auto replyLine = socket.readLine(16 * 1024 * 1024, static_cast<int>(deadline.remainingTimeMs()));
    Json result = Json::object();
    if (replyLine.has_value()) {
        const auto parsed = nj::parseJson(*replyLine);
        if (parsed && parsed->is_object()) result = *parsed;
        const Json *okVal = nj::findField(result, "ok");
        if (!okVal || !okVal->is_boolean()) return fail(playback ? "Invalid runtime reply" : "Invalid desktop reply");
        if (!okVal->get<bool>()) return report(std::move(result));
        if (playback && !validPlaybackReply(result, args)) return fail("Invalid playback timing reply");
    } else if (deadline.hasExpired() || socket.lastError() == muzaiten::native::SocketError::Timeout) {
        return fail(playback ? "Timed out waiting for playback timing" : "Timed out waiting for the desktop");
    } else if (process < 0) {
        return fail(playback ? "Runtime disconnected before replying" : "Desktop disconnected before replying");
    }
    if (process >= 0) {
        pollfd event{process, POLLIN, 0};
        int ready;
        do {
            ready = ::poll(&event, 1, static_cast<int>(deadline.remainingTimeMs()));
        } while (ready < 0 && errno == EINTR);
        if (ready <= 0 || !(event.revents & POLLIN)) return fail("Timed out waiting for process exit");
        const auto code = exitStatus(process, statFd).value_or(nj::getInt(result, "exit_code", -1));
        result["pid"] = static_cast<int64_t>(pid);
        result["exit_code"] = code >= 0 ? Json(code) : Json(nullptr);
        result["exited"] = true;
        if (code != 0 || !nj::getBool(result, "ok", false)) {
            result["ok"] = false;
            result["error"] = "Desktop shutdown failed";
        }
    }
    return report(std::move(result));
}
