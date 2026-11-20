#pragma once

#include "extensions/ExtensionTypes.h"

#include <QObject>
#include <QJsonObject>
#include <QString>
#include <QVector>
#include <QThread>
#include <functional>

struct ExtensionBacklog {
    QString extension;
    qint64 count = 0, oldestMs = 0;
};
struct ExtensionOutboxEvent {
    qint64 sequence = 0;
    QJsonObject data;
};
struct ExtensionStoredConnection {
    QString extension;
    QByteArray fingerprint;
    ExtensionConnectionStatus status;
    bool removed = false;
};
struct ExtensionConnectionOperation {
    enum class Kind { Load, Open, Remove, Work, ConsumeWake };
    Kind kind = Kind::Load;
    QString extension;
    QByteArray fingerprint, accountHash;
    ExtensionConnectionRef ref;
    std::optional<ExtensionConnectionRef> reopenOnly;
    ExtensionWorkStatus work;
    bool allowAfterRemoval = false;
    std::function<bool()> stillRequested;
};
// The SQLite connection and every durable write belong to a dedicated worker.
class ExtensionOutbox final : public QObject {
    Q_OBJECT
public:
    using Completion = std::function<void(bool, QString)>;
    explicit ExtensionOutbox(QString path, QObject *parent = nullptr);
    ~ExtensionOutbox() override;
    void initialize(Completion done);
    void append(QString extension, QJsonObject data, Completion done);
    void pending(QString extension, qint64 after, int limit,
                 std::function<void(QVector<ExtensionOutboxEvent>, QString)> done);
    void acknowledge(QString extension, qint64 sequence, Completion done);
    void backlogs(std::function<void(QVector<ExtensionBacklog>, QString)> done);
    void connections(ExtensionConnectionOperation operation,
                     std::function<void(QVector<ExtensionStoredConnection>, QString)> done);
    void shutdown(std::function<void()> done);
private:
    class Worker;
    Worker *m_worker;
    QThread *m_thread;
    bool m_closed = false;
};
