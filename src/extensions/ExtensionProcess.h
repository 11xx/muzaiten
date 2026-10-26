#pragma once

#include "extensions/ExtensionManifest.h"
#include <QHash>
#include <QObject>
#include <QProcess>
#include <QSet>
#include <QTimer>
#include <functional>

class ExtensionProcess final : public QObject {
    Q_OBJECT
public:
    using Reply = std::function<void(Async::Result<QJsonObject>)>;
    ExtensionProcess(ExtensionManifest manifest, QString data, QString state, QString cache,
                     QObject *parent = nullptr);
    ~ExtensionProcess() override;
    bool start();
    bool ready() const { return m_ready; }
    bool running() const;
    bool idle() const;
    void request(Async::RequestId id, QString method, QJsonObject params, int timeoutMs, Reply done);
    void cancel(Async::RequestId id);
    bool sendEvent(qint64 sequence, const QJsonObject &data);
    void stop();
    std::function<void()> becameReady;
    std::function<void(QString, bool)> stopped;
    std::function<void(qint64)> acknowledged;
    std::function<void(QString, QString)> statusChanged;
private:
    struct Pending {
        Async::RequestId caller = 0;
        QString method;
        QJsonObject params;
        qint64 deadline = 0;
        bool sent = false;
        Reply done;
    };
    ExtensionManifest m_manifest;
    QString m_data, m_state, m_cache;
    QProcess *m_process = nullptr;
    QTimer m_timer;
    QByteArray m_input;
    QHash<qint64, Pending> m_pending;
    QHash<qint64, qint64> m_tombstones;
    QHash<qint64, qint64> m_cancelOutstanding;
    qint64 m_nextId = 0, m_helloDeadline = 0;
    bool m_ready = false, m_stopping = false, m_failureReported = false;
    bool send(const QJsonObject &message);
    void readOutput();
    void receive(const QJsonObject &message);
    void tick();
    void fail(const QString &code);
    void finish(qint64 wireId, Async::Status status, QJsonObject value, QString code);
    void dispatch();
    void diagnostic(const QString &code);
};
