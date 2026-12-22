#pragma once

#include <QByteArray>
#include <QFile>
#include <QObject>
#include <QPointer>
#include <QQueue>
#include <QSocketNotifier>
#include <QString>

#include <arpa/inet.h>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <functional>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>

namespace muzaiten::test {

// Lightweight non-blocking POSIX stream socket wrapped in QObject (without
// Q_OBJECT so it can live header-only in tests without moc rules).
// Supports both AF_UNIX client connections and accepted AF_INET/AF_UNIX peers.
class NativeTestSocket final : public QObject {
public:
    explicit NativeTestSocket(QObject *parent = nullptr)
        : QObject(parent)
    {
    }

    NativeTestSocket(int fd, QObject *parent)
        : QObject(parent)
    {
        adoptFd(fd);
    }

    ~NativeTestSocket() override
    {
        abort();
    }

    void adoptFd(int fd)
    {
        abort();
        if (fd < 0) {
            return;
        }
        m_fd = fd;
        m_connected = true;
        m_connecting = false;
        m_peerClosed = false;
        setupNotifiers();
    }

    bool connectToServer(const QString &path)
    {
        abort();
        const QByteArray encoded = QFile::encodeName(path);
        sockaddr_un addr{};
        if (encoded.isEmpty() || encoded.size() >= static_cast<qsizetype>(sizeof(addr.sun_path))) {
            return false;
        }
        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, encoded.constData(), static_cast<size_t>(encoded.size()) + 1);

        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            return false;
        }
        const socklen_t addrLen = static_cast<socklen_t>(
            offsetof(sockaddr_un, sun_path) + static_cast<size_t>(encoded.size()) + 1);
        int rc = -1;
        do {
            rc = ::connect(fd, reinterpret_cast<const sockaddr *>(&addr), addrLen);
        } while (rc < 0 && errno == EINTR);

        if (rc == 0) {
            m_fd = fd;
            m_connected = true;
            m_connecting = false;
            m_peerClosed = false;
            setupNotifiers();
            return true;
        }
        if (errno == EINPROGRESS) {
            m_fd = fd;
            m_connected = false;
            m_connecting = true;
            m_peerClosed = false;
            setupNotifiers();
            if (m_writeNotifier != nullptr) {
                m_writeNotifier->setEnabled(true);
            }
            return true;
        }
        ::close(fd);
        return false;
    }

    bool waitForConnected(int timeoutMs = 2000)
    {
        if (m_connected) {
            return true;
        }
        if (!m_connecting || m_fd < 0) {
            return false;
        }
        pollfd pfd{m_fd, POLLOUT, 0};
        int rc = -1;
        do {
            rc = ::poll(&pfd, 1, timeoutMs);
        } while (rc < 0 && errno == EINTR);
        if (rc <= 0) {
            return false;
        }
        int soErr = 0;
        socklen_t len = sizeof(soErr);
        if (::getsockopt(m_fd, SOL_SOCKET, SO_ERROR, &soErr, &len) != 0 || soErr != 0) {
            abort();
            return false;
        }
        m_connecting = false;
        m_connected = true;
        if (m_writeNotifier != nullptr) {
            m_writeNotifier->setEnabled(m_writeOffset < m_writeBuf.size());
        }
        return true;
    }

    bool isConnected() const noexcept { return m_fd >= 0 && m_connected; }
    bool isUnconnected() const noexcept { return m_fd < 0 && !m_connecting; }
    int socketDescriptor() const noexcept { return m_fd; }

    void onReadyRead(std::function<void()> cb)
    {
        m_onReadyRead = std::move(cb);
        if (m_readNotifier != nullptr) {
            m_readNotifier->setEnabled(m_fd >= 0 && !m_peerClosed && static_cast<bool>(m_onReadyRead));
        }
    }

    void onDisconnected(std::function<void()> cb)
    {
        m_onDisconnected = std::move(cb);
    }

    qint64 write(const char *data, qint64 len)
    {
        if (data == nullptr || len <= 0) {
            return 0;
        }
        return write(QByteArray(data, static_cast<qsizetype>(len)));
    }

    qint64 write(const QByteArray &data)
    {
        if (m_fd < 0 || (!m_connected && !m_connecting)) {
            return -1;
        }
        if (data.isEmpty()) {
            return 0;
        }
        m_writeBuf.append(data);
        flush();
        return data.size();
    }

    void flush()
    {
        if (m_fd < 0 || !m_connected) {
            return;
        }
        while (m_writeOffset < m_writeBuf.size()) {
            const qsizetype rem = m_writeBuf.size() - m_writeOffset;
            const ssize_t n = ::send(m_fd, m_writeBuf.constData() + m_writeOffset,
                                     static_cast<size_t>(rem), MSG_NOSIGNAL);
            if (n > 0) {
                m_writeOffset += static_cast<qsizetype>(n);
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
        if (m_writeOffset >= m_writeBuf.size()) {
            m_writeBuf.clear();
            m_writeOffset = 0;
            if (m_writeNotifier != nullptr) {
                m_writeNotifier->setEnabled(false);
            }
            if (m_closeAfterWrite) {
                if (m_fd >= 0) {
                    ::shutdown(m_fd, SHUT_WR);
                }
                handleDisconnect();
            }
        } else {
            if (m_writeOffset >= 64 * 1024) {
                m_writeBuf.remove(0, m_writeOffset);
                m_writeOffset = 0;
            }
            if (m_writeNotifier != nullptr) {
                m_writeNotifier->setEnabled(true);
            }
        }
    }

    QByteArray readAll()
    {
        drainKernelRead();
        QByteArray out = std::exchange(m_readBuf, {});
        if (m_peerClosed && m_fd >= 0) {
            handleDisconnect();
        }
        return out;
    }

    QByteArray peek(qsizetype maxLen)
    {
        drainKernelRead();
        return m_readBuf.left(maxLen);
    }

    qsizetype bytesAvailable()
    {
        drainKernelRead();
        return m_readBuf.size();
    }

    bool canReadLine()
    {
        drainKernelRead();
        return m_readBuf.contains('\n');
    }

    QByteArray readLine()
    {
        drainKernelRead();
        const qsizetype nl = m_readBuf.indexOf('\n');
        if (nl < 0) {
            return {};
        }
        QByteArray line = m_readBuf.left(nl + 1);
        m_readBuf.remove(0, nl + 1);
        return line;
    }

    void disconnectFromHost()
    {
        if (m_fd < 0) {
            return;
        }
        m_closeAfterWrite = true;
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
        m_connected = false;
        m_connecting = false;
        m_closeAfterWrite = false;
        m_peerClosed = false;
        if (m_readNotifier != nullptr) {
            m_readNotifier->setEnabled(false);
            delete m_readNotifier;
            m_readNotifier = nullptr;
        }
        if (m_writeNotifier != nullptr) {
            m_writeNotifier->setEnabled(false);
            delete m_writeNotifier;
            m_writeNotifier = nullptr;
        }
        if (m_fd >= 0) {
            ::close(m_fd);
            m_fd = -1;
        }
        m_writeBuf.clear();
        m_writeOffset = 0;
    }

private:
    void setupNotifiers()
    {
        m_readNotifier = new QSocketNotifier(m_fd, QSocketNotifier::Read, this);
        m_readNotifier->setEnabled(static_cast<bool>(m_onReadyRead));
        QObject::connect(m_readNotifier, &QSocketNotifier::activated, this, [this]() {
            QPointer<NativeTestSocket> guard(this);
            const qsizetype before = m_readBuf.size();
            drainKernelRead();
            if (guard.isNull()) {
                return;
            }
            if ((m_readBuf.size() > before || !m_readBuf.isEmpty()) && m_onReadyRead) {
                m_onReadyRead();
            }
            if (!guard.isNull() && m_peerClosed && m_fd >= 0) {
                handleDisconnect();
            }
        });

        m_writeNotifier = new QSocketNotifier(m_fd, QSocketNotifier::Write, this);
        m_writeNotifier->setEnabled(false);
        QObject::connect(m_writeNotifier, &QSocketNotifier::activated, this, [this]() {
            if (m_connecting) {
                int soErr = 0;
                socklen_t len = sizeof(soErr);
                if (::getsockopt(m_fd, SOL_SOCKET, SO_ERROR, &soErr, &len) != 0 || soErr != 0) {
                    handleDisconnect();
                    return;
                }
                m_connecting = false;
                m_connected = true;
                if (m_readNotifier != nullptr) {
                    m_readNotifier->setEnabled(static_cast<bool>(m_onReadyRead));
                }
            }
            flush();
        });
    }

    void drainKernelRead()
    {
        if (m_fd < 0 || !m_connected || m_peerClosed) {
            return;
        }
        char buf[16384];
        for (;;) {
            const ssize_t n = ::recv(m_fd, buf, sizeof(buf), 0);
            if (n > 0) {
                m_readBuf.append(buf, static_cast<qsizetype>(n));
                continue;
            }
            if (n == 0) {
                m_peerClosed = true;
                if (m_readNotifier != nullptr) {
                    m_readNotifier->setEnabled(false);
                }
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            m_peerClosed = true;
            if (m_readNotifier != nullptr) {
                m_readNotifier->setEnabled(false);
            }
            break;
        }
    }

    void handleDisconnect()
    {
        const bool wasOpen = (m_fd >= 0 || m_connected || m_connecting);
        abort();
        if (wasOpen && m_onDisconnected) {
            auto cb = m_onDisconnected;
            cb();
        }
    }

    int m_fd = -1;
    bool m_connected = false;
    bool m_connecting = false;
    bool m_closeAfterWrite = false;
    bool m_peerClosed = false;
    QSocketNotifier *m_readNotifier = nullptr;
    QSocketNotifier *m_writeNotifier = nullptr;
    QByteArray m_readBuf;
    QByteArray m_writeBuf;
    qsizetype m_writeOffset = 0;
    std::function<void()> m_onReadyRead;
    std::function<void()> m_onDisconnected;
};

// Lightweight non-blocking IPv4 loopback (127.0.0.1) TCP test server.
class NativeTestTcpServer final : public QObject {
public:
    explicit NativeTestTcpServer(QObject *parent = nullptr)
        : QObject(parent)
    {
    }

    ~NativeTestTcpServer() override
    {
        close();
    }

    bool listen(uint16_t port = 0, int backlog = 32)
    {
        close();
        const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) {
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
        if (::bind(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0
            || ::listen(fd, backlog) != 0) {
            ::close(fd);
            return false;
        }
        sockaddr_in bound{};
        socklen_t len = sizeof(bound);
        if (::getsockname(fd, reinterpret_cast<sockaddr *>(&bound), &len) != 0) {
            ::close(fd);
            return false;
        }
        m_fd = fd;
        m_port = ntohs(bound.sin_port);
        m_acceptNotifier = new QSocketNotifier(m_fd, QSocketNotifier::Read, this);
        QObject::connect(m_acceptNotifier, &QSocketNotifier::activated, this, [this]() {
            acceptPending();
        });
        return true;
    }

    void close()
    {
        if (m_acceptNotifier != nullptr) {
            m_acceptNotifier->setEnabled(false);
            delete m_acceptNotifier;
            m_acceptNotifier = nullptr;
        }
        if (m_fd >= 0) {
            ::close(m_fd);
            m_fd = -1;
        }
        m_port = 0;
        while (!m_pending.isEmpty()) {
            delete m_pending.dequeue();
        }
    }

    bool isListening() const noexcept { return m_fd >= 0; }
    bool hasPendingConnections() const noexcept { return !m_pending.isEmpty(); }
    quint16 serverPort() const noexcept { return m_port; }

    void onNewConnection(std::function<void()> cb)
    {
        m_onNewConnection = std::move(cb);
    }

    void onConnection(std::function<void(NativeTestSocket *)> cb)
    {
        m_onConnection = std::move(cb);
    }

    NativeTestSocket *nextPendingConnection()
    {
        return m_pending.isEmpty() ? nullptr : m_pending.dequeue();
    }

private:
    void acceptPending()
    {
        QPointer<NativeTestTcpServer> guard(this);
        for (;;) {
            if (guard.isNull() || m_fd < 0) {
                break;
            }
            const int cfd = ::accept4(m_fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (cfd < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            auto *sock = new NativeTestSocket(cfd, this);
            if (m_onConnection) {
                m_onConnection(sock);
            } else {
                m_pending.enqueue(sock);
                if (m_onNewConnection) {
                    m_onNewConnection();
                }
            }
        }
    }

    int m_fd = -1;
    quint16 m_port = 0;
    QSocketNotifier *m_acceptNotifier = nullptr;
    QQueue<NativeTestSocket *> m_pending;
    std::function<void()> m_onNewConnection;
    std::function<void(NativeTestSocket *)> m_onConnection;
};

} // namespace muzaiten::test
