#include "cli/DesktopControlCli.h"
#include "app/StoreGeneration.h"
#include "app/TimingControl.h"
#include "runtime/JsonQt.h"
#include "domain/CoreStore.h"
#include "ipc/IpcSocket.h"
#include "native/Deadline.h"
#include "native/Json.h"
#include "native/ScopeGuard.h"
#include "native/Sockets.h"

#include <cerrno>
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

using namespace Qt::StringLiterals;
using muzaiten::native::Json;
namespace jsonqt = muzaiten::jsonqt;

namespace {
int printResult(const Json &result, bool json)
{
    const bool ok = jsonqt::boolField(result, "ok");
    if (json) {
        std::puts(muzaiten::native::dumpJsonSafe(result).c_str());
    } else if (!ok) {
        std::fprintf(stderr, "muzaiten: %s\n", qPrintable(jsonqt::qstr(result, "error")));
    } else if (jsonqt::hasField(result, "phases")) {
        for (const auto &row : jsonqt::fieldArray(result, "phases")) {
            std::printf("%s %.3f %d\n", qPrintable(jsonqt::qstr(row, "phase")),
                jsonqt::doubleField(row, "ms"), jsonqt::boolField(row, "ok") ? 1 : 0);
        }
    } else if (jsonqt::hasField(result, "plays")) {
        for (const auto &play : jsonqt::fieldArray(result, "plays"))
            for (const auto &row : jsonqt::fieldArray(play, "rows")) {
                std::printf("playback %.3f %s %s %s %d\n", jsonqt::doubleField(row, "ms"),
                    qPrintable(jsonqt::qstr(row, "process")), qPrintable(jsonqt::qstr(row, "correlation")),
                    qPrintable(jsonqt::qstr(row, "stage")), jsonqt::boolField(row, "ok") ? 1 : 0);
            }
    } else {
        std::puts(muzaiten::native::dumpJsonSafe(result, 4).c_str());
    }
    return ok ? 0 : 1;
}

bool validPlaybackReply(const Json &result, const Json &args)
{
    const Json *playsVal = jsonqt::findField(result, "plays");
    if (!playsVal || !playsVal->is_array() || jsonqt::hasField(result, "error")) return false;
    const auto &plays = *playsVal;
    const auto id = jsonqt::qstr(args, "correlation");
    const auto stage = jsonqt::qstr(args, "wait");
    if ((!id.isEmpty() || !stage.isEmpty()) && plays.size() != 1) return false;
    if (jsonqt::boolField(args, "last") && plays.size() > 1) return false;
    for (const auto &play : plays) {
        if (!play.is_object()) return false;
        const auto correlation = jsonqt::qstr(play, "correlation");
        if (correlation.isEmpty() || (!id.isEmpty() && correlation != id)) return false;
        const auto rows = jsonqt::fieldArray(play, "rows");
        if (rows.empty()) return false;
        if (!stage.isEmpty() && !TimingControl::reached(rows, "stage", stage,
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
        QByteArray record;
        char buf[4096];
        for (;;) {
            const ssize_t n = ::read(statFd, buf, sizeof(buf));
            if (n > 0) {
                record.append(buf, static_cast<qsizetype>(n));
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        const auto fields = record.mid(record.lastIndexOf(')') + 2).simplified().split(' ');
        bool valid = false;
        const int status = fields.value(49).toInt(&valid);
        if (valid && fields.value(0) == "Z" && status != 0) return decode(status);
    }
#ifdef PIDFD_GET_INFO
    // After reaping, pidfs can retain the wait status independently of procfs.
    struct pidfd_info info{};
    info.mask = PIDFD_INFO_EXIT;
    if (::ioctl(process, PIDFD_GET_INFO, &info) == 0 && (info.mask & PIDFD_INFO_EXIT)) return decode(info.exit_code);
#else
    Q_UNUSED(process);
#endif
    return {};
}
}

QString connectToDesktopOwner(muzaiten::native::UnixClientSocket &socket, const QString &stateDir,
                              const muzaiten::native::Deadline &deadline, bool wait)
{
    const std::string encodedPath = IpcSocket::controlPath(stateDir.toStdString());
    std::string socketError;
    if (!IpcSocket::validateSocketPath(encodedPath, &socketError)) return QString::fromStdString(socketError);
    int inotifyFd = -1;
    const auto closeInotify = muzaiten::native::makeScopeGuard([&] {
        if (inotifyFd >= 0) ::close(inotifyFd);
    });
    if (wait) {
        if (!IpcSocket::ensureSocketDirectory(encodedPath, &socketError)) return QString::fromStdString(socketError);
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
        if (!wait) return u"No running desktop owns this profile"_s;
        const auto remaining = deadline.remainingTimeMs();
        if (deadline.hasExpired() || remaining <= 0) return u"Timed out waiting for the profile owner"_s;
        if (inotifyFd < 0) return u"The profile runtime directory is unavailable"_s;
        socket.close();
        pollfd pfd{inotifyFd, POLLIN, 0};
        int ready = 0;
        do {
            const auto left = deadline.remainingTimeMs();
            if (left <= 0) return u"Timed out waiting for the profile owner"_s;
            ready = ::poll(&pfd, 1, static_cast<int>(left));
        } while (ready < 0 && errno == EINTR);
        if (ready <= 0) return u"Timed out waiting for the profile owner"_s;
        alignas(struct inotify_event) char buf[4096];
        for (;;) {
            const ssize_t n = ::read(inotifyFd, buf, sizeof(buf));
            if (n > 0) continue;
            if (n < 0 && errno == EINTR) continue;
            break;
        }
    }
}

int runDesktopControlCli(const QString &command, QStringList arguments, bool json)
{
    const auto fail = [json](const QString &message) {
        return printResult(Json{{"ok", false}, {"error", jsonqt::jstr(message)}}, json);
    };
    const bool playback = command == u"playback-timing";
    const bool navigation = command == u"navigate";
    const bool phaseWait = playback || command == u"startup";
    bool wait = false;
    int timeout = 5000;
    Json args = Json::object();
    if (navigation) {
        if (arguments.isEmpty() || arguments.first().startsWith(u"--")) return fail(u"navigate needs a target"_s);
        args["target"] = jsonqt::jstr(arguments.takeFirst());
    }
    while (!arguments.isEmpty()) {
        const auto flag = arguments.takeFirst();
        if (flag == u"--wait" && !wait) {
            wait = true;
            if (phaseWait) {
                if (arguments.isEmpty() || arguments.first().isEmpty() || arguments.first().startsWith(u"--"))
                    return fail(u"--wait needs a stage or phase name"_s);
                args["wait"] = jsonqt::jstr(arguments.takeFirst());
            } else {
                args["wait"] = true;
            }
        } else if (flag == u"--timeout" && !arguments.isEmpty()) {
            bool ok = false;
            timeout = arguments.takeFirst().toInt(&ok);
            if (!ok || timeout < 0 || timeout > 3600000) return fail(u"Timeout must be 0 to 3600000 ms"_s);
        } else if (playback && flag == u"--correlation" && !arguments.isEmpty()
            && !jsonqt::hasField(args, "last") && !jsonqt::hasField(args, "correlation")) {
            const auto id = arguments.takeFirst();
            if (!id.startsWith(u"attempt-") || id.mid(8).toULongLong() == 0) return fail(u"Expected an attempt ID"_s);
            args["correlation"] = jsonqt::jstr(id);
        } else if (playback && flag == u"--last" && !jsonqt::hasField(args, "correlation") && !jsonqt::hasField(args, "last")) {
            args["last"] = true;
        } else {
            return fail(u"Invalid desktop control arguments"_s);
        }
    }
    if (command == u"ui-state" && (wait || timeout != 5000)) return fail(u"ui state takes no options"_s);
    muzaiten::native::Deadline deadline(timeout);
    const auto generation = StoreGeneration::process();
    if (const auto core = generation.selectedCore())
        args["store_generation"] = core->generationId().text();
    const std::string stateDir = AppPaths::stateDir(generation.profile(), false);
    muzaiten::native::UnixClientSocket socket;
    const bool awaitOwner = wait && (command == u"instance" || command == u"startup");
    if (playback) {
        args["profile"] = IpcSocket::profileId(stateDir);
        const std::string encodedServer = IpcSocket::serverPath(stateDir);
        if (!socket.connect(encodedServer, static_cast<int>(deadline.remainingTimeMs())))
            return fail(u"No running runtime owns this profile"_s);
    } else if (const auto error = connectToDesktopOwner(socket, QString::fromStdString(stateDir), deadline, awaitOwner); !error.isEmpty()) {
        return fail(error);
    }
    int statFd = -1;
    pid_t pid = 0;
    int process = -1;
    const auto closeFds = muzaiten::native::makeScopeGuard([&] {
        if (statFd >= 0) ::close(statFd);
        if (process >= 0) ::close(process);
    });
    if (command == u"quit" && wait) {
        process = peerProcess(socket.fd(), pid);
        if (process < 0) return fail(u"Could not identify the desktop process"_s);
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
    const Json request{{"command", jsonqt::jstr(command)}, {"args", args}};
    const std::string encodedRequest = muzaiten::native::dumpJsonSafe(request) + '\n';
    (void)socket.writeAll(encodedRequest, static_cast<int>(deadline.remainingTimeMs()));
    const auto replyLine = socket.readLine(16 * 1024 * 1024, static_cast<int>(deadline.remainingTimeMs()));
    Json result = Json::object();
    if (replyLine.has_value()) {
        const auto parsed = muzaiten::native::parseJson(*replyLine);
        if (parsed && parsed->is_object()) result = *parsed;
        const Json *okVal = jsonqt::findField(result, "ok");
        if (!okVal || !okVal->is_boolean()) return fail(playback ? u"Invalid runtime reply"_s : u"Invalid desktop reply"_s);
        if (!okVal->get<bool>()) return printResult(result, json);
        if (playback && !validPlaybackReply(result, args)) return fail(u"Invalid playback timing reply"_s);
    } else if (deadline.hasExpired() || socket.lastError() == muzaiten::native::SocketError::Timeout) {
        return fail(playback ? u"Timed out waiting for playback timing"_s : u"Timed out waiting for the desktop"_s);
    } else if (process < 0) {
        return fail(playback ? u"Runtime disconnected before replying"_s : u"Desktop disconnected before replying"_s);
    }
    if (process >= 0) {
        pollfd event{process, POLLIN, 0};
        int ready;
        do {
            ready = ::poll(&event, 1, static_cast<int>(deadline.remainingTimeMs()));
        } while (ready < 0 && errno == EINTR);
        if (ready <= 0 || !(event.revents & POLLIN)) return fail(u"Timed out waiting for process exit"_s);
        const auto code = exitStatus(process, statFd).value_or(jsonqt::intField(result, "exit_code", -1));
        result["pid"] = static_cast<int64_t>(pid);
        result["exit_code"] = code >= 0 ? Json(code) : Json(nullptr);
        result["exited"] = true;
        if (code != 0 || !jsonqt::boolField(result, "ok")) {
            result["ok"] = false;
            result["error"] = "Desktop shutdown failed";
        }
    }
    return printResult(result, json);
}
