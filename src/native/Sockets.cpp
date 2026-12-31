#include "native/Sockets.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <system_error>
#include <thread>
#include <vector>

namespace muzaiten::native {

namespace {

using SteadyClock = std::chrono::steady_clock;

int remainingMs(SteadyClock::time_point deadline, bool infinite) noexcept
{
    if (infinite) {
        return -1;
    }
    const auto now = SteadyClock::now();
    if (now >= deadline) {
        return 0;
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    return static_cast<int>(std::min<int64_t>(ms, 24LL * 60LL * 60LL * 1000LL));
}

bool buildUnixAddress(std::string_view path, sockaddr_un &addr, socklen_t &addrLen,
                      SocketError &error, std::string &errorString)
{
    if (path.empty()) {
        error = SocketError::InvalidAddress;
        errorString = "Unix socket path is empty";
        return false;
    }
    if (path.find('\0') != std::string_view::npos) {
        error = SocketError::InvalidAddress;
        errorString = "Unix socket path contains an embedded NUL byte";
        return false;
    }
    if (path.size() >= sizeof(addr.sun_path)) {
        error = SocketError::PathTooLong;
        errorString = "Unix socket path exceeds sun_path limit";
        return false;
    }
    std::memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.data(), path.size());
    addr.sun_path[path.size()] = '\0';
    addrLen = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size() + 1);
    return true;
}

int pollInterruptible(int fd, short events, SteadyClock::time_point deadline, bool infinite,
                      const std::atomic<bool> *cancelFlag) noexcept
{
    for (;;) {
        if (cancelFlag != nullptr && cancelFlag->load(std::memory_order_acquire)) {
            errno = ECANCELED;
            return -1;
        }
        int slice = remainingMs(deadline, infinite);
        if (!infinite && slice <= 0) {
            return 0;
        }
        if (cancelFlag != nullptr) {
            slice = (slice < 0) ? 50 : std::min(slice, 50);
        }
        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = events;
        const int rc = ::poll(&pfd, 1, slice);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (rc > 0) {
            return rc;
        }
        if (cancelFlag == nullptr) {
            return 0;
        }
    }
}

// Waits for any of the descriptors and returns the position of a ready one, counted from one.
int pollInterruptible(std::span<const int> fds, short events, SteadyClock::time_point deadline, bool infinite,
                      const std::atomic<bool> *cancelFlag)
{
    std::vector<pollfd> polled;
    for (const int fd : fds) polled.push_back({.fd = fd, .events = events, .revents = 0});
    for (;;) {
        if (cancelFlag != nullptr && cancelFlag->load(std::memory_order_acquire)) {
            errno = ECANCELED;
            return -1;
        }
        int slice = remainingMs(deadline, infinite);
        if (!infinite && slice <= 0) return 0;
        if (cancelFlag != nullptr) slice = slice < 0 ? 50 : std::min(slice, 50);
        const int rc = ::poll(polled.data(), polled.size(), slice);
        if (rc < 0 && errno != EINTR) return -1;
        if (rc <= 0) continue;
        for (std::size_t i = 0; i < polled.size(); ++i) {
            if (polled[i].revents != 0) return static_cast<int>(i) + 1;
        }
    }
}

bool writeAllImpl(int fd, std::string_view data, int timeoutMs,
                  const std::atomic<bool> *cancelFlag,
                  SocketError &lastError, std::string &lastErrorString)
{
    if (fd < 0) {
        lastError = SocketError::Other;
        lastErrorString = "Socket is not open";
        return false;
    }
    const bool infinite = timeoutMs < 0;
    const auto deadline = SteadyClock::now() + std::chrono::milliseconds(std::max(0, timeoutMs));

    size_t sentTotal = 0;
    while (sentTotal < data.size()) {
        if (cancelFlag != nullptr && cancelFlag->load(std::memory_order_acquire)) {
            lastError = SocketError::Cancelled;
            lastErrorString = "Socket write cancelled";
            return false;
        }
        const ssize_t n = ::send(fd, data.data() + sentTotal, data.size() - sentTotal, MSG_NOSIGNAL);
        if (n > 0) {
            sentTotal += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            const int rc = pollInterruptible(fd, POLLOUT, deadline, infinite, cancelFlag);
            if (rc > 0) {
                continue;
            }
            if (rc == 0) {
                lastError = SocketError::Timeout;
                lastErrorString = "Timed out writing to socket";
                return false;
            }
            const int err = errno;
            if (err == ECANCELED) {
                lastError = SocketError::Cancelled;
                lastErrorString = "Socket write cancelled";
            } else {
                lastError = socketErrorFromErrno(err);
                lastErrorString = socketErrorString(err);
            }
            return false;
        }
        const int err = (n == 0) ? EPIPE : errno;
        lastError = socketErrorFromErrno(err);
        lastErrorString = socketErrorString(err);
        return false;
    }
    lastError = SocketError::None;
    lastErrorString.clear();
    return true;
}

std::optional<std::string> readLineImpl(int fd, std::string &readBuf, size_t maxBytes, int timeoutMs,
                                        bool stripCr, const std::atomic<bool> *cancelFlag,
                                        SocketError &lastError, std::string &lastErrorString)
{
    if (fd < 0) {
        lastError = SocketError::Other;
        lastErrorString = "Socket is not open";
        return std::nullopt;
    }
    const bool infinite = timeoutMs < 0;
    const auto deadline = SteadyClock::now() + std::chrono::milliseconds(std::max(0, timeoutMs));

    // Bytes already searched stay searched, so a long line costs one pass.
    size_t searched = 0;
    for (;;) {
        if (const size_t nl = readBuf.find('\n', searched); nl != std::string::npos) {
            if (nl > maxBytes) {
                lastError = SocketError::LineTooLong;
                lastErrorString = "Socket response line exceeds maximum size";
                return std::nullopt;
            }
            std::string line = readBuf.substr(0, nl);
            readBuf.erase(0, nl + 1);
            if (stripCr && !line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            lastError = SocketError::None;
            lastErrorString.clear();
            return line;
        }
        searched = readBuf.size();
        if (readBuf.size() > maxBytes) {
            lastError = SocketError::LineTooLong;
            lastErrorString = "Socket response line exceeds maximum size";
            return std::nullopt;
        }
        if (cancelFlag != nullptr && cancelFlag->load(std::memory_order_acquire)) {
            lastError = SocketError::Cancelled;
            lastErrorString = "Socket read cancelled";
            return std::nullopt;
        }

        char chunk[4096];
        const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
        if (n > 0) {
            readBuf.append(chunk, static_cast<size_t>(n));
            continue;
        }
        if (n == 0) {
            lastError = SocketError::PeerClosed;
            lastErrorString = "Peer closed socket";
            return std::nullopt;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            const int rc = pollInterruptible(fd, POLLIN, deadline, infinite, cancelFlag);
            if (rc > 0) {
                continue;
            }
            if (rc == 0) {
                lastError = SocketError::Timeout;
                lastErrorString = "Timed out reading from socket";
                return std::nullopt;
            }
            const int err = errno;
            if (err == ECANCELED) {
                lastError = SocketError::Cancelled;
                lastErrorString = "Socket read cancelled";
            } else {
                lastError = socketErrorFromErrno(err);
                lastErrorString = socketErrorString(err);
            }
            return std::nullopt;
        }
        const int err = errno;
        lastError = socketErrorFromErrno(err);
        lastErrorString = socketErrorString(err);
        return std::nullopt;
    }
}

} // namespace

SocketError socketErrorFromErrno(int err) noexcept
{
    switch (err) {
    case 0:
        return SocketError::None;
    case ENOENT:
    case ENOTDIR:
        return SocketError::NotFound;
    case ECONNREFUSED:
        return SocketError::Refused;
    case ETIMEDOUT:
        return SocketError::Timeout;
    case EPIPE:
    case ECONNRESET:
        return SocketError::PeerClosed;
    case ENAMETOOLONG:
        return SocketError::PathTooLong;
    case ECANCELED:
        return SocketError::Cancelled;
    default:
        return SocketError::Other;
    }
}

std::string socketErrorString(int err)
{
    if (err == 0) {
        return {};
    }
    return std::strerror(err);
}

NonBlockingConnectResult connectUnixNonBlocking(std::string_view path)
{
    NonBlockingConnectResult res;
    sockaddr_un addr{};
    socklen_t addrLen = 0;
    if (!buildUnixAddress(path, addr, addrLen, res.error, res.errorString)) {
        return res;
    }

    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        const int err = errno;
        res.error = socketErrorFromErrno(err);
        res.errorString = socketErrorString(err);
        return res;
    }

    int rc = -1;
    do {
        rc = ::connect(fd, reinterpret_cast<const sockaddr *>(&addr), addrLen);
    } while (rc < 0 && errno == EINTR);

    if (rc == 0) {
        res.fd = fd;
        res.inProgress = false;
        return res;
    }

    const int err = errno;
    if (err == EINPROGRESS) {
        res.fd = fd;
        res.inProgress = true;
        return res;
    }

    ::close(fd);
    res.error = socketErrorFromErrno(err);
    res.errorString = socketErrorString(err);
    return res;
}

std::pair<SocketError, std::string> finishNonBlockingConnect(int fd)
{
    int soErr = 0;
    socklen_t len = sizeof(soErr);
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &len) != 0) {
        const int err = errno;
        return {socketErrorFromErrno(err), socketErrorString(err)};
    }
    if (soErr != 0) {
        return {socketErrorFromErrno(soErr), socketErrorString(soErr)};
    }
    return {SocketError::None, {}};
}

// ---------------------------------------------------------------------------
// UnixClientSocket
// ---------------------------------------------------------------------------

UnixClientSocket::~UnixClientSocket()
{
    close();
}

UnixClientSocket::UnixClientSocket(UnixClientSocket &&other) noexcept
    : fd_(std::exchange(other.fd_, -1))
    , readBuf_(std::move(other.readBuf_))
    , lastError_(other.lastError_)
    , lastErrorString_(std::move(other.lastErrorString_))
{
    other.lastError_ = SocketError::None;
}

UnixClientSocket &UnixClientSocket::operator=(UnixClientSocket &&other) noexcept
{
    if (this != &other) {
        close();
        fd_ = std::exchange(other.fd_, -1);
        readBuf_ = std::move(other.readBuf_);
        lastError_ = other.lastError_;
        lastErrorString_ = std::move(other.lastErrorString_);
        other.lastError_ = SocketError::None;
    }
    return *this;
}

bool UnixClientSocket::connect(std::string_view path, int timeoutMs)
{
    close();
    lastError_ = SocketError::None;
    lastErrorString_.clear();

    sockaddr_un addr{};
    socklen_t addrLen = 0;
    if (!buildUnixAddress(path, addr, addrLen, lastError_, lastErrorString_)) {
        return false;
    }

    const bool infinite = timeoutMs < 0;
    const auto deadline = SteadyClock::now() + std::chrono::milliseconds(std::max(0, timeoutMs));

    for (;;) {
        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            const int err = errno;
            lastError_ = socketErrorFromErrno(err);
            lastErrorString_ = socketErrorString(err);
            return false;
        }

        int rc = -1;
        do {
            rc = ::connect(fd, reinterpret_cast<const sockaddr *>(&addr), addrLen);
        } while (rc < 0 && errno == EINTR);

        if (rc == 0) {
            fd_ = fd;
            return true;
        }

        const int err = errno;
        if (err == EINPROGRESS) {
            const int pollRc = pollInterruptible(fd, POLLOUT, deadline, infinite, nullptr);
            if (pollRc > 0) {
                auto [soErr, soMsg] = finishNonBlockingConnect(fd);
                if (soErr == SocketError::None) {
                    fd_ = fd;
                    return true;
                }
                ::close(fd);
                lastError_ = soErr;
                lastErrorString_ = std::move(soMsg);
                return false;
            }
            ::close(fd);
            if (pollRc == 0) {
                lastError_ = SocketError::Timeout;
                lastErrorString_ = "Timed out connecting to Unix socket";
            } else {
                const int perr = errno;
                lastError_ = socketErrorFromErrno(perr);
                lastErrorString_ = socketErrorString(perr);
            }
            return false;
        }

        ::close(fd);
        if (err == EAGAIN) {
            // Linux returns EAGAIN on AF_UNIX connect() when the listen backlog is
            // full. Retry briefly until the deadline expires.
            const int rem = remainingMs(deadline, infinite);
            if (!infinite && rem <= 0) {
                lastError_ = SocketError::Timeout;
                lastErrorString_ = "Timed out connecting to Unix socket";
                return false;
            }
            const int sleepMs = infinite ? 2 : std::min(rem, 2);
            ::poll(nullptr, 0, sleepMs);
            continue;
        }

        lastError_ = socketErrorFromErrno(err);
        lastErrorString_ = socketErrorString(err);
        return false;
    }
}

bool UnixClientSocket::writeAll(std::string_view data, int timeoutMs)
{
    return writeAllImpl(fd_, data, timeoutMs, nullptr, lastError_, lastErrorString_);
}

std::optional<std::string> UnixClientSocket::readLine(size_t maxBytes, int timeoutMs)
{
    return readLineImpl(fd_, readBuf_, maxBytes, timeoutMs, /*stripCr=*/false, nullptr,
                        lastError_, lastErrorString_);
}

void UnixClientSocket::close() noexcept
{
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    readBuf_.clear();
}

// ---------------------------------------------------------------------------
// TcpClientSocket
// ---------------------------------------------------------------------------

TcpClientSocket::~TcpClientSocket()
{
    close();
}

TcpClientSocket::TcpClientSocket(TcpClientSocket &&other) noexcept
    : fd_(std::exchange(other.fd_, -1))
    , readBuf_(std::move(other.readBuf_))
    , cancelFlag_(std::exchange(other.cancelFlag_, nullptr))
    , lastError_(other.lastError_)
    , lastErrorString_(std::move(other.lastErrorString_))
{
    other.lastError_ = SocketError::None;
}

TcpClientSocket &TcpClientSocket::operator=(TcpClientSocket &&other) noexcept
{
    if (this != &other) {
        close();
        fd_ = std::exchange(other.fd_, -1);
        readBuf_ = std::move(other.readBuf_);
        cancelFlag_ = std::exchange(other.cancelFlag_, nullptr);
        lastError_ = other.lastError_;
        lastErrorString_ = std::move(other.lastErrorString_);
        other.lastError_ = SocketError::None;
    }
    return *this;
}

bool TcpClientSocket::connect(std::string_view host, uint16_t port, int timeoutMs)
{
    close();
    lastError_ = SocketError::None;
    lastErrorString_.clear();

    if (isCancelled()) {
        lastError_ = SocketError::Cancelled;
        lastErrorString_ = "TCP connect cancelled";
        return false;
    }
    if (host.empty() || host.find('\0') != std::string_view::npos) {
        lastError_ = SocketError::InvalidAddress;
        lastErrorString_ = "Invalid host address";
        return false;
    }

    // Strip IPv6 brackets if passed (e.g. "[::1]").
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
        host.remove_prefix(1);
        host.remove_suffix(1);
    }

    const std::string hostStr(host);
    const std::string portStr = std::to_string(port);

    const bool infinite = timeoutMs < 0;
    const auto deadline = SteadyClock::now() + std::chrono::milliseconds(std::max(0, timeoutMs));

    addrinfo *res = nullptr;
    int gaiRc = 0;

    // Fast path: resolve numeric IPv4/IPv6 literals synchronously without DNS.
    {
        addrinfo numericHints{};
        numericHints.ai_family = AF_UNSPEC;
        numericHints.ai_socktype = SOCK_STREAM;
        numericHints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;
        gaiRc = ::getaddrinfo(hostStr.c_str(), portStr.c_str(), &numericHints, &res);
    }

    if (gaiRc == EAI_NONAME) {
        // Hostname lookup: run getaddrinfo on a short-lived detached helper so
        // connect() respects timeoutMs and cancelFlag_ instead of blocking
        // indefinitely on slow or unreachable DNS resolvers.
        if (isCancelled()) {
            lastError_ = SocketError::Cancelled;
            lastErrorString_ = "TCP connect cancelled";
            return false;
        }
        if (!infinite && remainingMs(deadline, infinite) <= 0) {
            lastError_ = SocketError::Timeout;
            lastErrorString_ = "Timed out resolving TCP host";
            return false;
        }

        struct ResolveState {
            std::mutex mutex;
            std::condition_variable cv;
            bool done = false;
            bool abandoned = false;
            int rc = 0;
            addrinfo *result = nullptr;
        };

        auto state = std::make_shared<ResolveState>();
        try {
            std::thread([state, hostCopy = hostStr, portCopy = portStr]() {
                addrinfo hints{};
                hints.ai_family = AF_UNSPEC;
                hints.ai_socktype = SOCK_STREAM;
                hints.ai_flags = AI_NUMERICSERV;
                addrinfo *localRes = nullptr;
                const int rc = ::getaddrinfo(hostCopy.c_str(), portCopy.c_str(), &hints, &localRes);
                {
                    std::scoped_lock lock(state->mutex);
                    if (state->abandoned) {
                        if (localRes != nullptr) {
                            ::freeaddrinfo(localRes);
                        }
                        return;
                    }
                    state->rc = rc;
                    state->result = localRes;
                    state->done = true;
                }
                state->cv.notify_one();
            }).detach();
        } catch (const std::system_error &e) {
            lastError_ = SocketError::Other;
            lastErrorString_ = e.what();
            return false;
        }

        std::unique_lock lock(state->mutex);
        for (;;) {
            if (state->done) {
                break;
            }
            if (isCancelled()) {
                state->abandoned = true;
                lastError_ = SocketError::Cancelled;
                lastErrorString_ = "TCP connect cancelled";
                return false;
            }
            int slice = remainingMs(deadline, infinite);
            if (!infinite && slice <= 0) {
                state->abandoned = true;
                lastError_ = SocketError::Timeout;
                lastErrorString_ = "Timed out resolving TCP host";
                return false;
            }
            if (cancelFlag_ != nullptr) {
                slice = (slice < 0) ? 25 : std::min(slice, 25);
            }
            if (slice < 0) {
                state->cv.wait(lock, [&]() { return state->done; });
            } else {
                state->cv.wait_for(lock, std::chrono::milliseconds(slice), [&]() { return state->done; });
            }
        }
        gaiRc = state->rc;
        res = state->result;
    }

    if (gaiRc != 0 || res == nullptr) {
        if (res != nullptr) {
            ::freeaddrinfo(res);
        }
        lastError_ = SocketError::InvalidAddress;
        lastErrorString_ = gaiRc != 0 ? ::gai_strerror(gaiRc) : "Could not resolve host";
        return false;
    }

    // Connections that have not answered yet. A slow address stays in the race
    // while the addresses after it are tried.
    std::vector<int> waiting;
    const auto finish = [&](int winner) {
        for (const int fd : waiting) {
            if (fd != winner) ::close(fd);
        }
        ::freeaddrinfo(res);
        if (winner < 0) return false;
        const int one = 1;
        (void)::setsockopt(winner, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        fd_ = winner;
        lastError_ = SocketError::None;
        lastErrorString_.clear();
        return true;
    };

    int addressesLeft = 0;
    for (const addrinfo *ai = res; ai != nullptr; ai = ai->ai_next) {
        ++addressesLeft;
    }
    for (addrinfo *ai = res; ai != nullptr; ai = ai->ai_next, --addressesLeft) {
        if (isCancelled()) {
            lastError_ = SocketError::Cancelled;
            lastErrorString_ = "TCP connect cancelled";
            break;
        }
        // An address that does not answer holds up the ones after it only for
        // its share of the time.
        const auto now = SteadyClock::now();
        const auto addressDeadline = deadline > now ? now + (deadline - now) / addressesLeft : deadline;
        const int fd = ::socket(ai->ai_family, ai->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, ai->ai_protocol);
        int rc = -1;
        if (fd >= 0) {
            do {
                rc = ::connect(fd, ai->ai_addr, ai->ai_addrlen);
            } while (rc < 0 && errno == EINTR);
        }
        if (rc == 0) {
            waiting.push_back(fd);
            return finish(fd);
        }
        if (const int err = errno; fd >= 0 && err == EINPROGRESS) {
            waiting.push_back(fd);
        } else {
            if (fd >= 0) ::close(fd);
            lastError_ = socketErrorFromErrno(err);
            lastErrorString_ = socketErrorString(err);
        }

        // A refused address passes its turn on at once. With no address after
        // it, every connection that is left has the rest of the time.
        int current = waiting.empty() || waiting.back() != fd ? -1 : fd;
        while (!waiting.empty() && (current >= 0 || ai->ai_next == nullptr)) {
            const int pollRc = pollInterruptible(waiting, POLLOUT, addressDeadline, infinite, cancelFlag_);
            if (pollRc == 0) {
                lastError_ = SocketError::Timeout;
                lastErrorString_ = "Timed out connecting to TCP host";
                break;
            }
            if (pollRc < 0) {
                const int perr = errno;
                const bool cancelled = perr == ECANCELED;
                lastError_ = cancelled ? SocketError::Cancelled : socketErrorFromErrno(perr);
                lastErrorString_ = cancelled ? "TCP connect cancelled" : socketErrorString(perr);
                return finish(-1);
            }
            const int ready = waiting[static_cast<std::size_t>(pollRc - 1)];
            auto [soErr, soMsg] = finishNonBlockingConnect(ready);
            if (soErr == SocketError::None) return finish(ready);
            ::close(ready);
            std::erase(waiting, ready);
            lastError_ = soErr;
            lastErrorString_ = std::move(soMsg);
            if (ready == current) current = -1;
        }
    }
    return finish(-1);
}

bool TcpClientSocket::writeAll(std::string_view data, int timeoutMs)
{
    return writeAllImpl(fd_, data, timeoutMs, cancelFlag_, lastError_, lastErrorString_);
}

std::optional<std::string> TcpClientSocket::readLine(size_t maxBytes, int timeoutMs)
{
    return readLineImpl(fd_, readBuf_, maxBytes, timeoutMs, /*stripCr=*/true, cancelFlag_,
                        lastError_, lastErrorString_);
}

void TcpClientSocket::close() noexcept
{
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    readBuf_.clear();
}

// ---------------------------------------------------------------------------
// UnixServerSocket
// ---------------------------------------------------------------------------

UnixServerSocket::~UnixServerSocket()
{
    close();
}

UnixServerSocket::UnixServerSocket(UnixServerSocket &&other) noexcept
    : fd_(std::exchange(other.fd_, -1))
    , path_(std::move(other.path_))
    , lastErrorString_(std::move(other.lastErrorString_))
{
}

UnixServerSocket &UnixServerSocket::operator=(UnixServerSocket &&other) noexcept
{
    if (this != &other) {
        close();
        fd_ = std::exchange(other.fd_, -1);
        path_ = std::move(other.path_);
        lastErrorString_ = std::move(other.lastErrorString_);
    }
    return *this;
}

void UnixServerSocket::removeSocketFile(std::string_view path) noexcept
{
    if (path.empty() || path.find('\0') != std::string_view::npos) {
        return;
    }
    const std::string pathStr(path);
    (void)::unlink(pathStr.c_str());
}

bool UnixServerSocket::listen(std::string_view path, bool userOnly, int backlog)
{
    close();
    lastErrorString_.clear();

    sockaddr_un addr{};
    socklen_t addrLen = 0;
    SocketError errCode = SocketError::None;
    if (!buildUnixAddress(path, addr, addrLen, errCode, lastErrorString_)) {
        return false;
    }

    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        lastErrorString_ = socketErrorString(errno);
        return false;
    }

    if (::bind(fd, reinterpret_cast<const sockaddr *>(&addr), addrLen) != 0) {
        lastErrorString_ = socketErrorString(errno);
        ::close(fd);
        return false;
    }

    const std::string pathStr(path);
    if (userOnly && ::chmod(pathStr.c_str(), 0600) != 0) {
        lastErrorString_ = socketErrorString(errno);
        ::close(fd);
        (void)::unlink(pathStr.c_str());
        return false;
    }

    if (::listen(fd, backlog) != 0) {
        lastErrorString_ = socketErrorString(errno);
        ::close(fd);
        (void)::unlink(pathStr.c_str());
        return false;
    }

    fd_ = fd;
    path_ = pathStr;
    return true;
}

int UnixServerSocket::acceptNonBlocking() const noexcept
{
    if (fd_ < 0) {
        errno = EBADF;
        return -1;
    }
    for (;;) {
        const int clientFd = ::accept4(fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (clientFd >= 0) {
            return clientFd;
        }
        if (errno == EINTR) {
            continue;
        }
        return -1;
    }
}

void UnixServerSocket::close() noexcept
{
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    if (!path_.empty()) {
        (void)::unlink(path_.c_str());
        path_.clear();
    }
}

// ---------------------------------------------------------------------------
// LoopbackTcpServer
// ---------------------------------------------------------------------------

LoopbackTcpServer::~LoopbackTcpServer()
{
    close();
}

LoopbackTcpServer::LoopbackTcpServer(LoopbackTcpServer &&other) noexcept
    : fd_(std::exchange(other.fd_, -1))
    , port_(std::exchange(other.port_, 0))
    , lastErrorString_(std::move(other.lastErrorString_))
{
}

LoopbackTcpServer &LoopbackTcpServer::operator=(LoopbackTcpServer &&other) noexcept
{
    if (this != &other) {
        close();
        fd_ = std::exchange(other.fd_, -1);
        port_ = std::exchange(other.port_, 0);
        lastErrorString_ = std::move(other.lastErrorString_);
    }
    return *this;
}

bool LoopbackTcpServer::listen(uint16_t port, int backlog)
{
    close();
    lastErrorString_.clear();

    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        lastErrorString_ = socketErrorString(errno);
        return false;
    }

    if (port != 0) {
        const int one = 1;
        (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);

    if (::bind(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0) {
        lastErrorString_ = socketErrorString(errno);
        ::close(fd);
        return false;
    }

    if (::listen(fd, backlog) != 0) {
        lastErrorString_ = socketErrorString(errno);
        ::close(fd);
        return false;
    }

    sockaddr_in bound{};
    socklen_t boundLen = sizeof(bound);
    if (::getsockname(fd, reinterpret_cast<sockaddr *>(&bound), &boundLen) != 0) {
        lastErrorString_ = socketErrorString(errno);
        ::close(fd);
        return false;
    }

    fd_ = fd;
    port_ = ntohs(bound.sin_port);
    return true;
}

int LoopbackTcpServer::acceptNonBlocking() const noexcept
{
    if (fd_ < 0) {
        errno = EBADF;
        return -1;
    }
    for (;;) {
        const int clientFd = ::accept4(fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (clientFd >= 0) {
            return clientFd;
        }
        if (errno == EINTR) {
            continue;
        }
        return -1;
    }
}

void LoopbackTcpServer::close() noexcept
{
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    port_ = 0;
}

} // namespace muzaiten::native
