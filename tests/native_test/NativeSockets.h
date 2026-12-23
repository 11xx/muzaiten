#pragma once

#include "NativeTest.h"
#include "native/EventLoop.h"
#include "native/Sockets.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace nt {

// Non-blocking POSIX AF_UNIX / AF_INET / AF_INET6 stream socket integrated
// with muzaiten::native::EventLoop. Safe against callback re-entrancy
// (including closing or destroying the socket from inside its own onReadyRead
// or onDisconnected handler).
class TestSocket final {
public:
    TestSocket() = default;

    explicit TestSocket(int fd)
    {
        adoptFd(fd);
    }

    ~TestSocket()
    {
        alive_.invalidate();
        abort();
    }

    TestSocket(const TestSocket &) = delete;
    TestSocket &operator=(const TestSocket &) = delete;
    TestSocket(TestSocket &&) = delete;
    TestSocket &operator=(TestSocket &&) = delete;

    void adoptFd(int fd)
    {
        abort();
        readBuf_.clear();
        if (fd < 0) {
            return;
        }
        loop_ = &muzaiten::native::EventLoop::requireCurrent();
        fd_ = fd;
        connected_ = true;
        connecting_ = false;
        peerClosed_ = false;
        updateFdInterest();
    }

    bool connectToUnix(std::string_view path)
    {
        abort();
        readBuf_.clear();
        auto res = muzaiten::native::connectUnixNonBlocking(path);
        if (res.fd < 0) {
            return false;
        }
        loop_ = &muzaiten::native::EventLoop::requireCurrent();
        fd_ = res.fd;
        connected_ = !res.inProgress;
        connecting_ = res.inProgress;
        peerClosed_ = false;
        updateFdInterest();
        return true;
    }

    // Convenience alias matching legacy NativeTestSocket.
    bool connectToServer(std::string_view path)
    {
        return connectToUnix(path);
    }

    bool connectToTcp(std::string_view host, std::uint16_t port)
    {
        abort();
        readBuf_.clear();
        if (host.empty() || port == 0) {
            return false;
        }

        const std::string hostStr(host);
        const std::string portStr = std::to_string(port);
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;

        addrinfo *res = nullptr;
        if (::getaddrinfo(hostStr.c_str(), portStr.c_str(), &hints, &res) != 0 || res == nullptr) {
            if (res != nullptr) {
                ::freeaddrinfo(res);
            }
            return false;
        }

        int connectedFd = -1;
        bool inProgress = false;
        for (addrinfo *ai = res; ai != nullptr; ai = ai->ai_next) {
            const int fd = ::socket(ai->ai_family, ai->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, ai->ai_protocol);
            if (fd < 0) {
                continue;
            }
            int rc = -1;
            do {
                rc = ::connect(fd, ai->ai_addr, ai->ai_addrlen);
            } while (rc < 0 && errno == EINTR);

            if (rc == 0) {
                const int one = 1;
                (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                connectedFd = fd;
                inProgress = false;
                break;
            }
            if (errno == EINPROGRESS) {
                const int one = 1;
                (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                connectedFd = fd;
                inProgress = true;
                break;
            }
            ::close(fd);
        }

        ::freeaddrinfo(res);
        if (connectedFd < 0) {
            return false;
        }

        loop_ = &muzaiten::native::EventLoop::requireCurrent();
        fd_ = connectedFd;
        connected_ = !inProgress;
        connecting_ = inProgress;
        peerClosed_ = false;
        updateFdInterest();
        return true;
    }

    [[nodiscard]] bool waitForConnected(int timeoutMs = 2000)
    {
        if (connected_) {
            return true;
        }
        if (!connecting_ || fd_ < 0) {
            return false;
        }
        (void)nt::waitFor([this] { return connected_ || (!connecting_ && fd_ < 0); }, timeoutMs);
        return connected_;
    }

    [[nodiscard]] bool isConnected() const noexcept { return fd_ >= 0 && connected_; }
    [[nodiscard]] bool isUnconnected() const noexcept { return fd_ < 0 && !connecting_; }
    [[nodiscard]] int socketDescriptor() const noexcept { return fd_; }

    void onReadyRead(std::function<void()> cb)
    {
        onReadyRead_ = std::move(cb);
        updateFdInterest();
    }

    void onDisconnected(std::function<void()> cb)
    {
        onDisconnected_ = std::move(cb);
        updateFdInterest();
    }

    std::ptrdiff_t write(const char *data, std::size_t len)
    {
        if (data == nullptr || len == 0) {
            return 0;
        }
        return write(std::string_view(data, len));
    }

    std::ptrdiff_t write(std::span<const std::uint8_t> data)
    {
        return write(std::string_view(reinterpret_cast<const char *>(data.data()), data.size()));
    }

    std::ptrdiff_t write(std::string_view data)
    {
        if (fd_ < 0 || (!connected_ && !connecting_)) {
            return -1;
        }
        if (data.empty()) {
            return 0;
        }
        writeBuf_.append(data.data(), data.size());
        flush();
        return static_cast<std::ptrdiff_t>(data.size());
    }

    void flush()
    {
        if (fd_ < 0 || !connected_) {
            return;
        }
        while (writeOffset_ < writeBuf_.size()) {
            const std::size_t rem = writeBuf_.size() - writeOffset_;
            const ssize_t n = ::send(fd_, writeBuf_.data() + writeOffset_, rem, MSG_NOSIGNAL);
            if (n > 0) {
                writeOffset_ += static_cast<std::size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                break;
            }
            handleDisconnect();
            return;
        }

        if (writeOffset_ >= writeBuf_.size()) {
            writeBuf_.clear();
            writeOffset_ = 0;
            updateFdInterest();
            if (closeAfterWrite_) {
                if (fd_ >= 0) {
                    (void)::shutdown(fd_, SHUT_WR);
                }
                handleDisconnect();
            }
        } else {
            if (writeOffset_ >= 64 * 1024) {
                writeBuf_.erase(0, writeOffset_);
                writeOffset_ = 0;
            }
            updateFdInterest();
        }
    }

    [[nodiscard]] std::string readAll()
    {
        drainKernelRead();
        std::string out = std::exchange(readBuf_, {});
        if (peerClosed_ && fd_ >= 0) {
            handleDisconnect();
        }
        return out;
    }

    [[nodiscard]] std::string peek(std::size_t maxLen)
    {
        drainKernelRead();
        return readBuf_.substr(0, maxLen);
    }

    [[nodiscard]] std::size_t bytesAvailable()
    {
        drainKernelRead();
        return readBuf_.size();
    }

    [[nodiscard]] bool canReadLine()
    {
        drainKernelRead();
        return readBuf_.find('\n') != std::string::npos;
    }

    [[nodiscard]] std::string readLine()
    {
        drainKernelRead();
        const std::size_t nl = readBuf_.find('\n');
        if (nl == std::string::npos) {
            return {};
        }
        std::string line = readBuf_.substr(0, nl + 1);
        readBuf_.erase(0, nl + 1);
        if (peerClosed_ && readBuf_.empty() && fd_ >= 0) {
            handleDisconnect();
        }
        return line;
    }

    [[nodiscard]] bool waitForReadyRead(int timeoutMs = 2000)
    {
        drainKernelRead();
        if (!readBuf_.empty()) {
            return true;
        }
        if (peerClosed_ || fd_ < 0) {
            return false;
        }
        (void)nt::waitFor([this] {
            drainKernelRead();
            return !readBuf_.empty() || peerClosed_ || fd_ < 0;
        }, timeoutMs);
        return !readBuf_.empty();
    }

    [[nodiscard]] bool waitForDisconnected(int timeoutMs = 2000)
    {
        if (isUnconnected()) {
            return true;
        }
        return nt::waitFor([this] {
            drainKernelRead();
            if (peerClosed_ && fd_ >= 0) {
                handleDisconnect();
            }
            return isUnconnected();
        }, timeoutMs);
    }

    void disconnectFromHost()
    {
        if (fd_ < 0) {
            return;
        }
        closeAfterWrite_ = true;
        flush();
    }

    void disconnectFromServer()
    {
        disconnectFromHost();
    }

    void close()
    {
        abort();
    }

    void abort()
    {
        connected_ = false;
        connecting_ = false;
        closeAfterWrite_ = false;
        peerClosed_ = false;
        if (watching_ && fd_ >= 0 && loop_ != nullptr) {
            (void)loop_->removeFd(fd_);
            watching_ = false;
            watchedEvents_ = 0;
        }
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
        writeBuf_.clear();
        writeOffset_ = 0;
    }

private:
    void updateFdInterest()
    {
        if (fd_ < 0 || loop_ == nullptr) {
            return;
        }
        std::uint32_t want = 0;
        if (connected_ && !peerClosed_) {
            want |= EPOLLIN;
        }
        if (connecting_ || (connected_ && writeOffset_ < writeBuf_.size())) {
            want |= EPOLLOUT;
        }

        if (want == 0) {
            if (watching_) {
                (void)loop_->removeFd(fd_);
                watching_ = false;
                watchedEvents_ = 0;
            }
            return;
        }

        if (!watching_) {
            watching_ = loop_->addFd(fd_, want, [this, tok = alive_.token()](std::uint32_t events) {
                if (tok.alive()) {
                    onFdEvent(events);
                }
            });
            watchedEvents_ = watching_ ? want : 0;
        } else if (want != watchedEvents_) {
            if (loop_->updateFd(fd_, want)) {
                watchedEvents_ = want;
            }
        }
    }

    void onFdEvent(std::uint32_t events)
    {
        const auto tok = alive_.token();
        if (connecting_ && (events & (EPOLLOUT | EPOLLERR | EPOLLHUP)) != 0) {
            auto [soErr, soMsg] = muzaiten::native::finishNonBlockingConnect(fd_);
            (void)soMsg;
            if (soErr != muzaiten::native::SocketError::None) {
                handleDisconnect();
                return;
            }
            connecting_ = false;
            connected_ = true;
            updateFdInterest();
            flush();
            if (!tok.alive()) {
                return;
            }
        }

        if (connected_ && (events & (EPOLLIN | EPOLLHUP | EPOLLERR)) != 0) {
            const std::size_t before = readBuf_.size();
            drainKernelRead();
            if (!tok.alive()) {
                return;
            }
            if ((readBuf_.size() > before || !readBuf_.empty()) && onReadyRead_) {
                auto cb = onReadyRead_;
                cb();
                if (!tok.alive()) {
                    return;
                }
            }
            if (peerClosed_ && fd_ >= 0) {
                handleDisconnect();
                return;
            }
        }

        if (connected_ && (events & EPOLLOUT) != 0) {
            flush();
        }
    }

    void drainKernelRead()
    {
        if (fd_ < 0 || !connected_ || peerClosed_) {
            return;
        }
        char buf[16384];
        for (;;) {
            const ssize_t n = ::recv(fd_, buf, sizeof(buf), 0);
            if (n > 0) {
                readBuf_.append(buf, static_cast<std::size_t>(n));
                continue;
            }
            if (n == 0) {
                peerClosed_ = true;
                updateFdInterest();
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            peerClosed_ = true;
            updateFdInterest();
            break;
        }
    }

    void handleDisconnect()
    {
        const bool wasOpen = (fd_ >= 0 || connected_ || connecting_);
        auto cb = onDisconnected_;
        abort();
        if (wasOpen && cb) {
            cb();
        }
    }

    muzaiten::native::AliveGuard alive_;
    muzaiten::native::EventLoop *loop_ = nullptr;
    int fd_ = -1;
    bool connected_ = false;
    bool connecting_ = false;
    bool closeAfterWrite_ = false;
    bool peerClosed_ = false;
    bool watching_ = false;
    std::uint32_t watchedEvents_ = 0;
    std::string readBuf_;
    std::string writeBuf_;
    std::size_t writeOffset_ = 0;
    std::function<void()> onReadyRead_;
    std::function<void()> onDisconnected_;
};

// Non-blocking IPv4 loopback (127.0.0.1) TCP test server integrated with EventLoop.
class TestTcpServer final {
public:
    TestTcpServer() = default;

    ~TestTcpServer()
    {
        alive_.invalidate();
        close();
    }

    TestTcpServer(const TestTcpServer &) = delete;
    TestTcpServer &operator=(const TestTcpServer &) = delete;
    TestTcpServer(TestTcpServer &&) = delete;
    TestTcpServer &operator=(TestTcpServer &&) = delete;

    bool listen(std::uint16_t port = 0, int backlog = 32)
    {
        close();
        if (!server_.listen(port, backlog)) {
            return false;
        }
        loop_ = &muzaiten::native::EventLoop::requireCurrent();
        watching_ = loop_->addFd(server_.fd(), EPOLLIN, [this, tok = alive_.token()](std::uint32_t) {
            if (tok.alive()) {
                acceptPending();
            }
        });
        if (!watching_) {
            server_.close();
            return false;
        }
        return true;
    }

    void close()
    {
        if (watching_ && server_.isListening() && loop_ != nullptr) {
            (void)loop_->removeFd(server_.fd());
            watching_ = false;
        }
        server_.close();
        pending_.clear();
    }

    [[nodiscard]] bool isListening() const noexcept { return server_.isListening(); }
    [[nodiscard]] bool hasPendingConnections() const noexcept { return !pending_.empty(); }
    [[nodiscard]] std::uint16_t serverPort() const noexcept { return server_.port(); }

    void onNewConnection(std::function<void()> cb)
    {
        onNewConnection_ = std::move(cb);
    }

    void onConnection(std::function<void(std::unique_ptr<TestSocket>)> cb)
    {
        onConnection_ = std::move(cb);
    }

    [[nodiscard]] std::unique_ptr<TestSocket> nextPendingConnection()
    {
        if (pending_.empty()) {
            return nullptr;
        }
        auto sock = std::move(pending_.front());
        pending_.pop_front();
        return sock;
    }

    [[nodiscard]] bool waitForNewConnection(int timeoutMs = 2000)
    {
        if (!pending_.empty()) {
            return true;
        }
        return nt::waitFor([this] { return !pending_.empty() || !server_.isListening(); }, timeoutMs)
            && !pending_.empty();
    }

private:
    void acceptPending()
    {
        const auto tok = alive_.token();
        for (;;) {
            if (!tok.alive() || !server_.isListening()) {
                break;
            }
            const int cfd = server_.acceptNonBlocking();
            if (cfd < 0) {
                break;
            }
            auto sock = std::make_unique<TestSocket>(cfd);
            if (onConnection_) {
                auto cb = onConnection_;
                cb(std::move(sock));
            } else {
                pending_.push_back(std::move(sock));
                if (onNewConnection_) {
                    auto cb = onNewConnection_;
                    cb();
                }
            }
        }
    }

    muzaiten::native::AliveGuard alive_;
    muzaiten::native::EventLoop *loop_ = nullptr;
    muzaiten::native::LoopbackTcpServer server_;
    bool watching_ = false;
    std::deque<std::unique_ptr<TestSocket>> pending_;
    std::function<void()> onNewConnection_;
    std::function<void(std::unique_ptr<TestSocket>)> onConnection_;
};

// Non-blocking AF_UNIX stream test server integrated with EventLoop.
class TestLocalServer final {
public:
    TestLocalServer() = default;

    ~TestLocalServer()
    {
        alive_.invalidate();
        close();
    }

    TestLocalServer(const TestLocalServer &) = delete;
    TestLocalServer &operator=(const TestLocalServer &) = delete;
    TestLocalServer(TestLocalServer &&) = delete;
    TestLocalServer &operator=(TestLocalServer &&) = delete;

    static void removeServer(std::string_view path) noexcept
    {
        muzaiten::native::UnixServerSocket::removeSocketFile(path);
    }

    bool listen(std::string_view path, bool userOnly = true, int backlog = 64)
    {
        close();
        if (!server_.listen(path, userOnly, backlog)) {
            return false;
        }
        loop_ = &muzaiten::native::EventLoop::requireCurrent();
        watching_ = loop_->addFd(server_.fd(), EPOLLIN, [this, tok = alive_.token()](std::uint32_t) {
            if (tok.alive()) {
                acceptPending();
            }
        });
        if (!watching_) {
            server_.close();
            return false;
        }
        return true;
    }

    void close()
    {
        if (watching_ && server_.isListening() && loop_ != nullptr) {
            (void)loop_->removeFd(server_.fd());
            watching_ = false;
        }
        server_.close();
        pending_.clear();
    }

    [[nodiscard]] bool isListening() const noexcept { return server_.isListening(); }
    [[nodiscard]] bool hasPendingConnections() const noexcept { return !pending_.empty(); }
    [[nodiscard]] const std::string &serverPath() const noexcept { return server_.path(); }

    void onNewConnection(std::function<void()> cb)
    {
        onNewConnection_ = std::move(cb);
    }

    void onConnection(std::function<void(std::unique_ptr<TestSocket>)> cb)
    {
        onConnection_ = std::move(cb);
    }

    [[nodiscard]] std::unique_ptr<TestSocket> nextPendingConnection()
    {
        if (pending_.empty()) {
            return nullptr;
        }
        auto sock = std::move(pending_.front());
        pending_.pop_front();
        return sock;
    }

    [[nodiscard]] bool waitForNewConnection(int timeoutMs = 2000)
    {
        if (!pending_.empty()) {
            return true;
        }
        return nt::waitFor([this] { return !pending_.empty() || !server_.isListening(); }, timeoutMs)
            && !pending_.empty();
    }

private:
    void acceptPending()
    {
        const auto tok = alive_.token();
        for (;;) {
            if (!tok.alive() || !server_.isListening()) {
                break;
            }
            const int cfd = server_.acceptNonBlocking();
            if (cfd < 0) {
                break;
            }
            auto sock = std::make_unique<TestSocket>(cfd);
            if (onConnection_) {
                auto cb = onConnection_;
                cb(std::move(sock));
            } else {
                pending_.push_back(std::move(sock));
                if (onNewConnection_) {
                    auto cb = onNewConnection_;
                    cb();
                }
            }
        }
    }

    muzaiten::native::AliveGuard alive_;
    muzaiten::native::EventLoop *loop_ = nullptr;
    muzaiten::native::UnixServerSocket server_;
    bool watching_ = false;
    std::deque<std::unique_ptr<TestSocket>> pending_;
    std::function<void()> onNewConnection_;
    std::function<void(std::unique_ptr<TestSocket>)> onConnection_;
};

} // namespace nt
