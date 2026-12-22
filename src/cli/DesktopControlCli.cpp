#include "cli/DesktopControlCli.h"
#include "app/StoreGeneration.h"
#include "app/TimingControl.h"
#include "domain/CoreStore.h"
#include "ipc/IpcSocket.h"
#include "native/Deadline.h"
#include "native/ScopeGuard.h"
#include "native/Sockets.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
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

namespace {
int printResult(const QJsonObject &result, bool json)
{
    const bool ok = result.value(u"ok"_s).toBool();
    if (json) {
        std::puts(QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
    } else if (!ok) {
        std::fprintf(stderr, "muzaiten: %s\n", qPrintable(result.value(u"error"_s).toString()));
    } else if (result.contains(u"phases"_s)) {
        for (const auto &value : result.value(u"phases"_s).toArray()) {
            const auto row = value.toObject();
            std::printf("%s %.3f %d\n", qPrintable(row.value(u"phase"_s).toString()),
                row.value(u"ms"_s).toDouble(), row.value(u"ok"_s).toBool());
        }
    } else if (result.contains(u"plays"_s)) {
        for (const auto &play : result.value(u"plays"_s).toArray())
            for (const auto &value : play.toObject().value(u"rows"_s).toArray()) {
                const auto row = value.toObject();
                std::printf("playback %.3f %s %s %s %d\n", row.value(u"ms"_s).toDouble(),
                    qPrintable(row.value(u"process"_s).toString()), qPrintable(row.value(u"correlation"_s).toString()),
                    qPrintable(row.value(u"stage"_s).toString()), row.value(u"ok"_s).toBool());
            }
    } else {
        std::puts(QJsonDocument(result).toJson(QJsonDocument::Indented).trimmed().constData());
    }
    return ok ? 0 : 1;
}

bool validPlaybackReply(const QJsonObject &result, const QJsonObject &args)
{
    if (!result.value(u"plays"_s).isArray() || result.contains(u"error"_s)) return false;
    const auto plays = result.value(u"plays"_s).toArray();
    const auto id = args.value(u"correlation"_s).toString();
    const auto stage = args.value(u"wait"_s).toString();
    if ((!id.isEmpty() || !stage.isEmpty()) && plays.size() != 1) return false;
    if (args.value(u"last"_s).toBool() && plays.size() > 1) return false;
    for (const auto &item : plays) {
        const auto play = item.toObject();
        const auto correlation = play.value(u"correlation"_s).toString();
        if (correlation.isEmpty() || (!id.isEmpty() && correlation != id)) return false;
        const auto rows = play.value(u"rows"_s).toArray();
        if (rows.isEmpty()) return false;
        if (!stage.isEmpty() && !TimingControl::reached(rows, u"stage"_s, stage,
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
    const auto path = IpcSocket::controlPath(stateDir);
    QString socketError;
    if (!IpcSocket::validateSocketPath(path, &socketError)) return socketError;
    const std::string encodedPath = path.toStdString();
    int inotifyFd = -1;
    const auto closeInotify = muzaiten::native::makeScopeGuard([&] {
        if (inotifyFd >= 0) ::close(inotifyFd);
    });
    if (wait) {
        if (!IpcSocket::ensureSocketDirectory(path, &socketError)) return socketError;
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
        return printResult({{u"ok"_s, false}, {u"error"_s, message}}, json);
    };
    const bool playback = command == u"playback-timing";
    const bool navigation = command == u"navigate";
    const bool phaseWait = playback || command == u"startup";
    bool wait = false;
    int timeout = 5000;
    QJsonObject args;
    if (navigation) {
        if (arguments.isEmpty() || arguments.first().startsWith(u"--")) return fail(u"navigate needs a target"_s);
        args.insert(u"target"_s, arguments.takeFirst());
    }
    while (!arguments.isEmpty()) {
        const auto flag = arguments.takeFirst();
        if (flag == u"--wait" && !wait) {
            wait = true;
            if (phaseWait) {
                if (arguments.isEmpty() || arguments.first().isEmpty() || arguments.first().startsWith(u"--"))
                    return fail(u"--wait needs a stage or phase name"_s);
                args.insert(u"wait"_s, arguments.takeFirst());
            } else {
                args.insert(u"wait"_s, true);
            }
        } else if (flag == u"--timeout" && !arguments.isEmpty()) {
            bool ok = false;
            timeout = arguments.takeFirst().toInt(&ok);
            if (!ok || timeout < 0 || timeout > 3600000) return fail(u"Timeout must be 0 to 3600000 ms"_s);
        } else if (playback && flag == u"--correlation" && !arguments.isEmpty()
            && !args.contains(u"last"_s) && !args.contains(u"correlation"_s)) {
            const auto id = arguments.takeFirst();
            if (!id.startsWith(u"attempt-") || id.mid(8).toULongLong() == 0) return fail(u"Expected an attempt ID"_s);
            args.insert(u"correlation"_s, id);
        } else if (playback && flag == u"--last" && !args.contains(u"correlation"_s) && !args.contains(u"last"_s)) {
            args.insert(u"last"_s, true);
        } else {
            return fail(u"Invalid desktop control arguments"_s);
        }
    }
    if (command == u"ui-state" && (wait || timeout != 5000)) return fail(u"ui state takes no options"_s);
    muzaiten::native::Deadline deadline(timeout);
    const auto generation = StoreGeneration::process();
    if (const auto core = generation.selectedCore())
        args.insert(u"store_generation"_s, QString::fromStdString(core->generationId().text()));
    const auto stateDir = AppPaths::stateDir(generation.profile(), false);
    muzaiten::native::UnixClientSocket socket;
    const bool awaitOwner = wait && (command == u"instance" || command == u"startup");
    if (playback) {
        args.insert(u"profile"_s, IpcSocket::profileId(stateDir));
        const std::string encodedServer = IpcSocket::serverPath(stateDir).toStdString();
        if (!socket.connect(encodedServer, static_cast<int>(deadline.remainingTimeMs())))
            return fail(u"No running runtime owns this profile"_s);
    } else if (const auto error = connectToDesktopOwner(socket, stateDir, deadline, awaitOwner); !error.isEmpty()) {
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
    args.insert(u"timeout_ms"_s, static_cast<qint64>(deadline.remainingTimeMs()));
    const QJsonObject request{{u"command"_s, command}, {u"args"_s, args}};
    const QByteArray encodedRequest = QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n';
    (void)socket.writeAll(std::string_view(encodedRequest.constData(), static_cast<size_t>(encodedRequest.size())),
                          static_cast<int>(deadline.remainingTimeMs()));
    const auto replyLine = socket.readLine(16 * 1024 * 1024, static_cast<int>(deadline.remainingTimeMs()));
    QJsonObject result;
    if (replyLine.has_value()) {
        result = QJsonDocument::fromJson(QByteArray(replyLine->data(), static_cast<qsizetype>(replyLine->size()))).object();
        if (!result.value(u"ok"_s).isBool()) return fail(playback ? u"Invalid runtime reply"_s : u"Invalid desktop reply"_s);
        if (!result.value(u"ok"_s).toBool()) return printResult(result, json);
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
        const auto code = exitStatus(process, statFd).value_or(result.value(u"exit_code"_s).toInt(-1));
        result.insert(u"pid"_s, pid);
        result.insert(u"exit_code"_s, code >= 0 ? QJsonValue(code) : QJsonValue(QJsonValue::Null));
        result.insert(u"exited"_s, true);
        if (code != 0 || !result.value(u"ok"_s).toBool()) {
            result.insert(u"ok"_s, false);
            result.insert(u"error"_s, u"Desktop shutdown failed"_s);
        }
    }
    return printResult(result, json);
}
