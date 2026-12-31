#include "cli/DesktopControlCli.h"

#include "core/HelperPaths.h"
#include "ipc/IpcSocket.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/ScopeGuard.h"
#include "native/Sockets.h"
#include "native/Utf8.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <list>
#include <poll.h>
#include <stdexcept>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

namespace {
namespace fs = std::filesystem;
namespace nj = muzaiten::native;
using nj::Json;

bool sameNode(const fs::path &path, const struct stat &expected)
{
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 && st.st_dev == expected.st_dev && st.st_ino == expected.st_ino;
}

// An update replaces the installed file while the old copy keeps running.
bool runsBinary(const fs::path &proc, const fs::path &binary, const struct stat &exe)
{
    if (sameNode(binary, exe)) return true;
    std::error_code ec;
    const auto installed = fs::canonical(binary, ec);
    return !ec && fs::read_symlink(proc / "exe", ec) == installed.string() + " (deleted)";
}

// A PID in an unlocked file is never an authority. For a busy lock, require
// the kernel's write flock on that exact inode, held by the recorded process.
bool holdsLock(const fs::path &proc, pid_t pid, const struct stat &lock)
{
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(proc / "fd", ec)) {
        if (!sameNode(entry.path(), lock)) continue;
        std::ifstream info(proc / "fdinfo" / entry.path().filename());
        for (std::string line; std::getline(info, line);) {
            int owner = 0;
            if (std::sscanf(line.c_str(), "lock: %*d: FLOCK ADVISORY WRITE %d", &owner) == 1 && owner == pid)
                return sameNode(entry.path(), lock);
        }
    }
    return false;
}

struct Process {
    pid_t pid;
    const char *role;
    fs::path proc = fs::path("/proc") / std::to_string(pid);
    int fd = static_cast<int>(::syscall(SYS_pidfd_open, pid, 0u));
    struct stat exe{};
    std::string start;
    bool stopped = false;
    const char *method = "asked";

    Process(pid_t id, const char *name) : pid(id), role(name) {}
    Process(const Process &) = delete;
    ~Process() { if (fd >= 0) ::close(fd); }

    bool exited(int waitMs = 0) const
    {
        pollfd event{fd, POLLIN, 0};
        return ::poll(&event, 1, waitMs) == 1 && (event.revents & (POLLIN | POLLHUP));
    }

    bool verify(pid_t parent = 0)
    {
        struct stat user{};
        if (pid == ::getpid() || fd < 0 || ::stat(proc.c_str(), &user) || user.st_uid != ::geteuid()) return false;
        const auto row = nj::readFileText(proc / "stat");
        if (!row || row->rfind(')') == std::string::npos) return false;
        const auto fields = nj::split(std::string_view(*row).substr(row->rfind(')') + 2), ' ');
        if (fields.size() < 20 || (parent && fields[1] != std::to_string(parent))) return false;
        stopped = fields[0] == "T";
        // The parent chooses a helper's program, and the helper may still be about to start it.
        const bool helper = std::string_view(role) == "helper";
        if (start.empty()) {
            if (!helper && ::stat((proc / "exe").c_str(), &exe)) return false;
            start = fields[19];
        }
        return start == fields[19] && (helper || sameNode(proc / "exe", exe)) && !exited();
    }

    void send(int sig)
    {
        if (exited() || (sig == SIGCONT && !stopped)) return;
        const bool verified = verify();
        if (verified && sig == SIGCONT && !stopped) return;
        if (!verified || ::syscall(SYS_pidfd_send_signal, fd, sig, nullptr, 0u) != 0) {
            // A process that is ending loses its program before its exit shows.
            if (exited(1000)) return;
            throw std::runtime_error("Could not safely signal a profile process");
        }
        if (sig == SIGTERM) method = "terminated";
        if (sig == SIGKILL) method = "killed";
    }
};

using Processes = std::list<Process>;

// Pin descendants before their parent can exit and leave them reparented.
// Workers may fork from any thread and may create their own process groups.
void collectChildren(Processes &processes)
{
    for (auto &parent : processes) {
        if (parent.exited() || std::string_view(parent.role) == "window") continue;
        std::error_code ec;
        for (const auto &task : fs::directory_iterator(parent.proc / "task", ec)) {
            std::ifstream children(task.path() / "children");
            if (!children && fs::exists(task.path()) && !parent.exited())
                throw std::runtime_error("Could not check player helpers");
            for (pid_t pid; children >> pid;) {
                if (std::ranges::any_of(processes, [pid](auto &p) { return p.pid == pid && !p.exited(); })) continue;
                auto &child = processes.emplace_back(pid, "helper");
                if (!child.verify(parent.pid) || parent.exited()) {
                    if (!child.exited() && fs::exists(child.proc))
                        throw std::runtime_error("Could not verify a player helper");
                    processes.pop_back();
                }
            }
        }
        if (ec && !parent.exited()) throw std::runtime_error("Could not check player threads");
    }
}

struct Endpoint {
    const bool player;
    const std::string lockPath;
    const std::string socketPath;
    nj::UnixClientSocket socket;
    Process *owner = nullptr;

    void inspect(Processes &processes)
    {
        const bool connected = socket.connect(socketPath, 0);
        const bool absent = !connected && (socket.lastError() == nj::SocketError::NotFound ||
                                            socket.lastError() == nj::SocketError::Refused);
        int fd = ::open(lockPath.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0 && errno == ENOENT && absent) return;
        auto close = nj::makeScopeGuard([&] { if (fd >= 0) ::close(fd); });
        struct stat st{};
        if (fd < 0 || ::fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != ::geteuid() || st.st_nlink != 1)
            throw std::runtime_error("Could not verify the profile lock");
        char record[1024]{}, local[256]{};
        const auto count = ::read(fd, record, sizeof(record) - 1);
        const auto lines = nj::split(record, '\n');
        pid_t pid = 0;
        const auto number = std::from_chars(record, record + std::max<ssize_t>(0, count), pid);
        const bool valid = count == st.st_size && lines.size() >= 4 && number.ec == std::errc{} &&
                           *number.ptr == '\n' && pid > 0 && !lines[1].empty() &&
                           !::gethostname(local, sizeof(local)) && lines[2] == local;
        if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
            if (!valid || !absent || !sameNode(lockPath, st) || ::unlink(lockPath.c_str()) != 0)
                throw std::runtime_error("Could not verify a stale profile lock");
            return;
        }
        const char *refusal = player ? "Maintenance or an unverified process owns the profile lock"
                                     : "Could not verify the desktop owner";
        if (errno != EWOULDBLOCK || !valid) throw std::runtime_error(refusal);
        owner = &processes.emplace_back(pid, player ? "player" : "window");
        const auto binary = player ? "/proc/self/exe" : muzaiten::helper_paths::resolveHelperExecutable("muzaiten-umber");
        if (!owner->verify() || !runsBinary(owner->proc, binary, owner->exe) || !holdsLock(owner->proc, pid, st) ||
            !sameNode(lockPath, st)) throw std::runtime_error(refusal);
        if (connected) {
            ucred peer{};
            socklen_t size = sizeof(peer);
            if (::getsockopt(socket.fd(), SOL_SOCKET, SO_PEERCRED, &peer, &size) ||
                peer.uid != ::geteuid() || peer.pid != pid) throw std::runtime_error(refusal);
        } else if (player && (lines.size() < 7 || lines[5] != "runtime")) {
            throw std::runtime_error(refusal);
        }
    }

    void ask(Json args, const nj::Deadline &deadline)
    {
        if (!owner || owner->exited()) return;
        if (socket.isOpen()) {
            args["wait"] = true;
            if (!player) args["timeout_ms"] = std::max<int64_t>(1, deadline.remainingTimeMs());
            Json request{{"command", player ? "runtime-shutdown" : "quit"}, {"args", args}};
            socket.writeAll(nj::dumpJsonSafe(request) + '\n', static_cast<int>(deadline.remainingTimeMs()));
        }
        owner->send(SIGCONT);
    }
};

bool awaitExit(Processes &processes, const nj::Deadline &deadline)
{
    for (;;) {
        std::vector<pollfd> events;
        for (const auto &p : processes) if (!p.exited()) events.push_back({p.fd, POLLIN, 0});
        if (events.empty()) return true;
        if (deadline.hasExpired()) return false;
        ::poll(events.data(), events.size(), static_cast<int>(std::min<int64_t>(100, deadline.remainingTimeMs())));
        collectChildren(processes);
    }
}

bool catchesTerm(const Process &p)
{
    // The runtime uses SA_RESETHAND. A second SIGTERM during a store commit
    // would bypass the shutdown watchdog and terminate it immediately.
    std::ifstream status(p.proc / "status");
    unsigned long long mask = 0;
    for (std::string line; std::getline(status, line);)
        if (std::sscanf(line.c_str(), "SigCgt: %llx", &mask) == 1) return mask & (1ULL << (SIGTERM - 1));
    return false;
}
} // namespace

int forceQuitProfile(const std::string &state, const std::string &generation, int timeout, bool json)
{
    Processes processes;
    std::string error;
    try {
        const nj::Deadline polite(timeout);
        Endpoint window{false, IpcSocket::desktopLockPath(state), IpcSocket::controlPath(state), {}};
        Endpoint runtime{true, IpcSocket::lockPath(state), IpcSocket::serverPath(state), {}};
        runtime.inspect(processes);
        window.inspect(processes);
        collectChildren(processes);
        Json args = Json::object();
        if (!generation.empty()) args["store_generation"] = generation;
        window.ask(args, polite);
        // Give the window a head start so it can set its child shutdown flag
        // before the runtime disconnects. A standalone player needs its own request.
        if (window.owner && runtime.owner) {
            runtime.owner->send(SIGCONT);
            awaitExit(processes, nj::Deadline(std::min<int64_t>(200, polite.remainingTimeMs())));
        }
        runtime.ask(args, polite);
        if (!awaitExit(processes, polite)) {
            for (auto &p : processes) {
                if (&p != runtime.owner || catchesTerm(p)) p.send(SIGTERM);
                p.send(SIGCONT);
            }
            if (!awaitExit(processes, nj::Deadline(8500))) {
                for (auto &p : processes) p.send(SIGKILL);
                if (!awaitExit(processes, nj::Deadline(1000))) error = "Profile processes are still running";
            }
        }
        Processes remaining;
        window.inspect(remaining);
        runtime.inspect(remaining);
        if (!remaining.empty()) error = "Another process now owns this profile";
    } catch (const std::exception &e) {
        error = e.what();
    }
    Json result{{"ok", error.empty()}, {"stopped", Json::array()}};
    for (const auto &p : processes) {
        if (!p.exited()) continue;
        result["stopped"].push_back({{"role", p.role}, {"pid", p.pid}, {"method", p.method}});
        if (!json) std::printf("%s (PID %d): %s\n", p.role, p.pid, p.method);
    }
    if (!error.empty()) result["error"] = error;
    else if (processes.empty()) result["message"] = "Nothing is running for this profile.";
    if (json) std::puts(nj::dumpJsonSafe(result).c_str());
    else if (!error.empty()) std::fprintf(stderr, "muzaiten: %s\n", error.c_str());
    else if (processes.empty()) std::puts(nj::getString(result, "message").c_str());
    return error.empty() ? 0 : 1;
}
