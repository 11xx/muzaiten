#pragma once

#include "extensions/ExtensionManifest.h"
#include "native/EventLoop.h"
#include <QHash>
#include <QSet>
#include <functional>
#include <atomic>
#include <memory>

class ExtensionDiagnostics {
public:
    void append(QString line)
    {
        bytes += line.toUtf8().size() + 1;
        lines.append(std::move(line));
        while (lines.size() > 200 || bytes > 65536)
            bytes -= lines.takeFirst().toUtf8().size() + 1;
    }
    const QStringList &entries() const { return lines; }

private:
    QStringList lines;
    qsizetype bytes = 0;
};

class ExtensionProcess final {
public:
    struct Incoming {
        explicit Incoming(qint64 deadlineMs);
        bool active() const;
        qint64 remainingMs() const;
        void retire();
        std::function<void()> onRetired; // process thread only
    private:
        std::atomic<bool> canceled = false;
        qint64 deadline;
    };
    using IncomingReply = std::function<void(muzaiten::native::Json, QString)>;
    using Reply = std::function<void(Async::Result<muzaiten::native::Json>)>;
    ExtensionProcess(ExtensionManifest manifest, QString data, QString state, QString cache,
                     std::shared_ptr<ExtensionDiagnostics> diagnostics = std::make_shared<ExtensionDiagnostics>(),
                     muzaiten::native::Json effectiveSettings = muzaiten::native::Json::object(),
                     muzaiten::native::EventLoop *loop = nullptr);
    ~ExtensionProcess();

    ExtensionProcess(const ExtensionProcess &) = delete;
    ExtensionProcess &operator=(const ExtensionProcess &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }
    const muzaiten::native::Json &effectiveSettings() const { return m_effectiveSettings; }
    static QString publicReason(const QString &value);
    static QString requestError(const QString &method, const muzaiten::native::Json &error,
                                const std::optional<ExtensionConnectionRef> &scope = std::nullopt);
    bool start();
    bool ready() const { return m_ready; }
    bool stopping() const { return m_stopping; }
    bool running() const;
    bool idle() const;
    void request(Async::RequestId id, QString method, muzaiten::native::Json params, int timeoutMs, Reply done, quint64 timingAttempt = 0, bool speculativeCleanup = false);
    void cancel(Async::RequestId id);
    void retireConnection(const ExtensionConnectionRef &connection);
    bool sendEvent(qint64 sequence, const muzaiten::native::Json &data);
    void stop();
    bool waitForReadyRead(int timeoutMs);
    std::function<void()> becameReady;
    std::function<void(QString, std::optional<ExtensionConnectionRef>, QString)> accountReply;
    std::function<void(QString, bool)> stopped;
    std::function<qsizetype()> speculativeLeaseCount;
    std::function<void(qint64)> acknowledged;
    std::function<void(QString, muzaiten::native::Json)> notified;
    std::function<void(QString, muzaiten::native::Json, std::shared_ptr<Incoming>, IncomingReply)> requested;
    std::function<void(const QString &leaseId, const QString &occurrence,
                       const std::optional<ExtensionConnectionRef> &scope, bool speculative)> releaseAbandonedLease;
private:
    struct Pending {
        Async::RequestId caller = 0;
        QString method;
        muzaiten::native::Json params = muzaiten::native::Json::object();
        qint64 deadline = 0;
        bool sent = false;
        Reply done;
        quint64 timingAttempt = 0;
    };
    struct RunState;
    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::native::AliveGuard m_alive;
    ExtensionManifest m_manifest;
    QString m_data, m_state, m_cache;
    muzaiten::native::Json m_effectiveSettings = muzaiten::native::Json::object();
    std::shared_ptr<RunState> m_runState;
    quint64 m_runGeneration = 0;
    bool m_running = false;
    muzaiten::native::NativeTimer m_timer;
    QByteArray m_input;
    qsizetype m_inputOffset = 0;
    quint64 m_timingRun = 0;
    QByteArray m_stderrLine;
    bool m_dropStderrLine = false;
    std::shared_ptr<ExtensionDiagnostics> m_diagnostics;
    void readTimingOutput(const QByteArray &bytes);
    void drainPendingStdout();
    void handleStdoutChunk(QByteArray chunk);
    void handleProcessExited();
    QHash<qint64, Pending> m_pending;
    QSet<qint64> m_speculativeWire;
    QHash<qint64, std::shared_ptr<Incoming>> m_incoming;
    QSet<qint64> m_sensitiveIncoming;
    QHash<qint64, qint64> m_incomingRetired;
    qint64 m_lastIncoming = 0;
    QHash<qint64, qint64> m_tombstones;
    QHash<qint64, qint64> m_cancelOutstanding;
    QHash<qint64, muzaiten::native::Json> m_abandonedMedia;
    qint64 m_nextId = 0, m_helloDeadline = 0;
    qint64 m_processGroupId = 0;
    qint64 m_logWindowStart = 0;
    int m_logFrameCount = 0;
    bool m_ready = false, m_stopping = false, m_failureReported = false;
    bool m_readScheduled = false;
    bool send(const muzaiten::native::Json &message, quint64 timingAttempt = 0, bool sensitive = false);
    void killProcessGroup();
    void readOutput();
    void receive(const muzaiten::native::Json &message, qsizetype lineBytes);
    void tick();
    void fail(const QString &code);
    void finish(qint64 wireId, Async::Status status, muzaiten::native::Json value, QString code, QString reason = {},
                std::optional<qint64> retryAfterMs = std::nullopt);
    void terminate(qint64 id, Async::Status status, const QString &code);
    void releaseAbandonedMedia(const muzaiten::native::Json &params, const muzaiten::native::Json &value);
    void finishIncoming(qint64 id, muzaiten::native::Json value, QString code);
    void clearIncoming();
    void receiveRequest(const muzaiten::native::Json &message);
    void dispatch();
    void diagnostic(const QString &code);
};
