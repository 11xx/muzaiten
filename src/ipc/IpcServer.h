#pragma once

#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QString>

#include <functional>
#include <memory>

class QLockFile;
class QLocalServer;
class QLocalSocket;

// Newline-delimited JSON command socket (the muzaitenctl endpoint).
//
// Pure transport: it owns the QLocalServer, framing, and parse errors, and
// hands every well-formed request to the installed handler. The handler
// returns the reply payload; a payload carrying an "error" key is sent as
// {"ok": false, "error": ...}, anything else as {"ok": true, ...payload}.
// A handler that can only answer later calls deferReply() instead, and the
// connection's replies still go out in request order.
// Requests look like {"command": "status", "args": {...}} — one per line.
class IpcServer final : public QObject {
    Q_OBJECT

public:
    using Handler = std::function<QJsonObject(const QString &command, const QJsonObject &args)>;
    using Reply = std::function<void(const QJsonObject &payload)>;
    using DisconnectHandler = std::function<void()>;

    explicit IpcServer(QObject *parent = nullptr);
    ~IpcServer() override;

    void setHandler(Handler handler);
    // Called by the handler while it runs: the request is answered by the
    // first call of the returned Reply, from any later point on the owning
    // thread, and the handler's return value is discarded. Replies to later
    // requests on the same connection wait for it. When `onDisconnect` is
    // given, it runs if the client disconnects before this request is answered.
    // Outside a handler call it returns an empty Reply.
    Reply deferReply(DisconnectHandler onDisconnect = {});
    QObject *requester() const;
    // Returns whether `requester` (from requester()) is still an open, live
    // client connection able to receive a reply.
    bool isRequesterConnected(const QObject *requester) const;

    // Listens at the given path, taking an
    // atomic per-state lock before removing any stale socket file. False +
    // lastError() on failure; never fatal to the app.
    bool listen(QString path, QString lockPath = {});
    bool listenForDesktop(const QString &stateDir);
    bool listenForRuntime(const QString &stateDir);
    QString serverPath() const;
    QString lastError() const;

private:
    void onNewConnection();
    void onReadyRead(QLocalSocket *socket);
    QByteArray replyFor(const QByteArray &line);
    void answer(QLocalSocket *socket, quint64 request, const QByteArray &reply);

    // Per connection: the next request number, the next reply to write, and
    // replies that are ready but wait for an earlier deferred one.
    struct ReplyOrder {
        quint64 nextRequest = 0;
        quint64 nextReply = 0;
        QHash<quint64, QByteArray> ready;
        QHash<quint64, DisconnectHandler> disconnectHandlers;
    };
    // The request a handler is answering right now; deferReply() reads it.
    struct HandlerCall {
        QLocalSocket *socket = nullptr;
        quint64 request = 0;
        bool deferred = false;
    };

    QLocalServer *m_server = nullptr;
    Handler m_handler;
    QHash<QLocalSocket *, QByteArray> m_buffers;
    QHash<QLocalSocket *, ReplyOrder> m_replyOrder;
    HandlerCall *m_handlerCall = nullptr;
    std::unique_ptr<QLockFile> m_lock;
    QString m_desktopState;
    QString m_path;
    QString m_lastError;
};
