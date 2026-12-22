#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace muzaiten::native {

enum class SocketError {
    None,
    NotFound,
    Refused,
    Timeout,
    PeerClosed,
    PathTooLong,
    Cancelled,
    LineTooLong,
    InvalidAddress,
    Other,
};

[[nodiscard]] SocketError socketErrorFromErrno(int err) noexcept;
[[nodiscard]] std::string socketErrorString(int err);

struct NonBlockingConnectResult {
    int fd = -1;
    bool inProgress = false;
    SocketError error = SocketError::None;
    std::string errorString;
};

// Opens a non-blocking CLOEXEC AF_UNIX stream socket and initiates connect().
// On success, fd >= 0 and inProgress indicates whether the caller must wait
// for POLLOUT and then call finishNonBlockingConnect(fd).
[[nodiscard]] NonBlockingConnectResult connectUnixNonBlocking(std::string_view path);

// Checks SO_ERROR after a non-blocking connect() signals POLLOUT.
[[nodiscard]] std::pair<SocketError, std::string> finishNonBlockingConnect(int fd);

// Synchronous POSIX AF_UNIX stream client socket (SOCK_CLOEXEC).
class UnixClientSocket final {
public:
    UnixClientSocket() noexcept = default;
    ~UnixClientSocket();

    UnixClientSocket(const UnixClientSocket &) = delete;
    UnixClientSocket &operator=(const UnixClientSocket &) = delete;
    UnixClientSocket(UnixClientSocket &&other) noexcept;
    UnixClientSocket &operator=(UnixClientSocket &&other) noexcept;

    // Connects to the Unix domain socket at path. timeoutMs < 0 waits
    // indefinitely; timeoutMs == 0 succeeds only if connect completes at once.
    bool connect(std::string_view path, int timeoutMs = 2000);

    // Writes all bytes in data using MSG_NOSIGNAL within timeoutMs.
    bool writeAll(std::string_view data, int timeoutMs = 5000);

    // Reads a single '\n'-terminated line (returned without the trailing '\n').
    // Fails with SocketError::LineTooLong if the line exceeds maxBytes.
    std::optional<std::string> readLine(size_t maxBytes = 4 * 1024 * 1024, int timeoutMs = 5000);

    void close() noexcept;

    [[nodiscard]] bool isOpen() const noexcept { return fd_ >= 0; }
    [[nodiscard]] int fd() const noexcept { return fd_; }
    [[nodiscard]] SocketError lastError() const noexcept { return lastError_; }
    [[nodiscard]] const std::string &lastErrorString() const noexcept { return lastErrorString_; }

private:
    int fd_ = -1;
    std::string readBuf_;
    SocketError lastError_ = SocketError::None;
    std::string lastErrorString_;
};

// Synchronous POSIX TCP client socket (SOCK_CLOEXEC) with optional external
// cancellation flag for interruptible connect/read/write waits.
class TcpClientSocket final {
public:
    TcpClientSocket() noexcept = default;
    ~TcpClientSocket();

    TcpClientSocket(const TcpClientSocket &) = delete;
    TcpClientSocket &operator=(const TcpClientSocket &) = delete;
    TcpClientSocket(TcpClientSocket &&other) noexcept;
    TcpClientSocket &operator=(TcpClientSocket &&other) noexcept;

    void setCancelFlag(const std::atomic<bool> *cancel) noexcept { cancelFlag_ = cancel; }

    bool connect(std::string_view host, uint16_t port, int timeoutMs = 5000);
    bool writeAll(std::string_view data, int timeoutMs = 5000);

    // Reads a single '\n'-terminated line (returned without trailing "\r\n" or
    // '\n'). Fails with SocketError::LineTooLong if the line exceeds maxBytes.
    std::optional<std::string> readLine(size_t maxBytes = 128 * 1024, int timeoutMs = 5000);

    void close() noexcept;

    [[nodiscard]] bool isOpen() const noexcept { return fd_ >= 0; }
    [[nodiscard]] int fd() const noexcept { return fd_; }
    [[nodiscard]] SocketError lastError() const noexcept { return lastError_; }
    [[nodiscard]] const std::string &lastErrorString() const noexcept { return lastErrorString_; }

private:
    [[nodiscard]] bool isCancelled() const noexcept
    {
        return cancelFlag_ != nullptr && cancelFlag_->load(std::memory_order_acquire);
    }

    int fd_ = -1;
    std::string readBuf_;
    const std::atomic<bool> *cancelFlag_ = nullptr;
    SocketError lastError_ = SocketError::None;
    std::string lastErrorString_;
};

// Non-blocking POSIX AF_UNIX stream listening socket (SOCK_NONBLOCK | SOCK_CLOEXEC).
class UnixServerSocket final {
public:
    UnixServerSocket() noexcept = default;
    ~UnixServerSocket();

    UnixServerSocket(const UnixServerSocket &) = delete;
    UnixServerSocket &operator=(const UnixServerSocket &) = delete;
    UnixServerSocket(UnixServerSocket &&other) noexcept;
    UnixServerSocket &operator=(UnixServerSocket &&other) noexcept;

    // Unlinks an existing socket file at path (ignoring ENOENT).
    static void removeSocketFile(std::string_view path) noexcept;

    // Binds and listens at path. When userOnly is true, sets permissions to
    // 0600 before calling listen() so no peer can connect with wider mode bits.
    bool listen(std::string_view path, bool userOnly = true, int backlog = 64);

    // Accepts one pending connection with SOCK_NONBLOCK | SOCK_CLOEXEC.
    // Returns -1 when no connection is ready (EAGAIN/EWOULDBLOCK) or on error.
    int acceptNonBlocking() const noexcept;

    void close() noexcept;

    [[nodiscard]] bool isListening() const noexcept { return fd_ >= 0; }
    [[nodiscard]] int fd() const noexcept { return fd_; }
    [[nodiscard]] const std::string &path() const noexcept { return path_; }
    [[nodiscard]] const std::string &lastErrorString() const noexcept { return lastErrorString_; }

private:
    int fd_ = -1;
    std::string path_;
    std::string lastErrorString_;
};

// Non-blocking POSIX IPv4 loopback (127.0.0.1) TCP listening socket.
class LoopbackTcpServer final {
public:
    LoopbackTcpServer() noexcept = default;
    ~LoopbackTcpServer();

    LoopbackTcpServer(const LoopbackTcpServer &) = delete;
    LoopbackTcpServer &operator=(const LoopbackTcpServer &) = delete;
    LoopbackTcpServer(LoopbackTcpServer &&other) noexcept;
    LoopbackTcpServer &operator=(LoopbackTcpServer &&other) noexcept;

    // Binds 127.0.0.1:<port> (0 selects an ephemeral port) and starts listening.
    bool listen(uint16_t port = 0, int backlog = 16);

    // Accepts one pending connection with SOCK_NONBLOCK | SOCK_CLOEXEC.
    // Returns -1 when no connection is ready (EAGAIN/EWOULDBLOCK) or on error.
    int acceptNonBlocking() const noexcept;

    void close() noexcept;

    [[nodiscard]] bool isListening() const noexcept { return fd_ >= 0; }
    [[nodiscard]] int fd() const noexcept { return fd_; }
    [[nodiscard]] uint16_t port() const noexcept { return port_; }
    [[nodiscard]] const std::string &lastErrorString() const noexcept { return lastErrorString_; }

private:
    int fd_ = -1;
    uint16_t port_ = 0;
    std::string lastErrorString_;
};

} // namespace muzaiten::native
