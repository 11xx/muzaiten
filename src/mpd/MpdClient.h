#pragma once

#include "mpd/MpdTrack.h"
#include "native/Sockets.h"

#include <QString>
#include <QVector>

#include <atomic>
#include <functional>
#include <optional>

class MpdClient final {
public:
    MpdClient();
    ~MpdClient();

    static bool isReadOnlyCommand(const QString &command);

    // Optional cancellation flag (owned by the caller). When set true, the
    // blocking connect/read waits return promptly instead of running to their
    // full timeout. The pointed-to flag may live on another thread.
    void setCancelFlag(const std::atomic_bool *cancel)
    {
        m_cancelFlag = cancel;
        m_socket.setCancelFlag(cancel);
    }

    bool connectToServer(const QString &host, quint16 port, int timeoutMs, QString *error);
    bool authenticate(const QString &password, int timeoutMs, QString *error);
    QVector<MpdTrack> listAllInfo(QString *error);
    bool streamListAllInfo(const std::function<bool(MpdTrack)> &receive, QString *error);
    QStringList sentCommands() const;

private:
    std::optional<QByteArray> readLine(int timeoutMs, QString *error);
    bool isCancelled() const { return m_cancelFlag != nullptr && m_cancelFlag->load(); }

    muzaiten::native::TcpClientSocket m_socket;
    QStringList m_sentCommands;
    const std::atomic_bool *m_cancelFlag = nullptr;
};
