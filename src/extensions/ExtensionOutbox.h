#pragma once

#include "extensions/ExtensionTypes.h"
#include "native/EventLoop.h"
#include "native/Json.h"

#include <QString>
#include <QVector>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

namespace muzaiten::native {
class SqliteDb;
}

struct ExtensionReportGroup {
    QString extension, connection;
    qint64 count = 0, oldestMs = 0, lastSequence = 0, visible = 0, oldestVisibleMs = 0;
    bool operator==(const ExtensionReportGroup &) const = default;
};
enum class ExtensionReportAction { ValidateRetry, Hide, Discard };
struct ExtensionBacklog {
    QString extension;
    qint64 count = 0, oldestMs = 0;
    QVector<ExtensionReportGroup> groups;
};
struct ExtensionOutboxEvent {
    qint64 sequence = 0;
    muzaiten::native::Json data = muzaiten::native::Json::object();
    QString connectionId;
    qint64 connectionGeneration = 0;
    QString occurrenceId;
    QString leaseId;
    QString listenId;
};
struct ExtensionSessionListen {
    QString extension;
    QString session;
    QString listenId;
    QString recordingId;
    QString occurrenceId;
    QString connectionId;
    qint64 createdMs = 0;
};
struct ExtensionCredentialSlot {
    QByteArray fingerprint;
    QString name;
    ExtensionSecretBackend backend;
    bool operator==(const ExtensionCredentialSlot &) const = default;
};
struct ExtensionStoredConnection {
    QString extension;
    QByteArray fingerprint;
    ExtensionConnectionStatus status;
    bool removed = false;
    QByteArray accountHash;
    QByteArray credentialFingerprint;
    bool legacyCredentials = false;
    QStringList legacySlotNames;
    QList<ExtensionCredentialSlot> credentials;
};
struct ExtensionConnectionOperation {
    enum class Kind { Load, Open, Remove, Work, ConsumeWake, MigrateFingerprint, RegisterCredentials, IndexLegacyCredentials, ForgetCredential };
    Kind kind = Kind::Load;
    QString extension;
    QByteArray fingerprint, newFingerprint, accountHash;
    ExtensionConnectionRef ref;
    std::optional<ExtensionConnectionRef> reopenOnly;
    ExtensionWorkStatus work;
    QList<ExtensionCredentialSlot> credentials;
    bool allowAfterRemoval = false;
    bool completeLegacyIndex = false;
    std::function<bool()> stillRequested;
};
// The SQLite connection and every durable write belong to a dedicated worker.
class ExtensionOutbox final {
public:
    static constexpr int currentSchemaVersion = 5;
    using Completion = std::function<void(bool, QString)>;
    using MigrationHook = std::function<bool(muzaiten::native::SqliteDb &)>;
    explicit ExtensionOutbox(QString path, muzaiten::native::EventLoop *ownerLoop = nullptr);
    ~ExtensionOutbox();

    ExtensionOutbox(const ExtensionOutbox &) = delete;
    ExtensionOutbox &operator=(const ExtensionOutbox &) = delete;
    // Test-only hook invoked inside the migration transaction before commit
    // verification so negative controls can verify faulty migrations fail and roll back.
    void setMigrationTestHook(MigrationHook hook);
    void initialize(Completion done);
    void append(QString extension, muzaiten::native::Json data, Completion done);
    void pending(QString extension, qint64 after, int limit,
                 std::function<void(QVector<ExtensionOutboxEvent>, QString)> done);
    void pendingForConnection(QString extension, QString connectionId, bool allowLegacy, qint64 after, int limit,
                              std::function<void(QVector<ExtensionOutboxEvent>, QString)> done);
    void acknowledge(QString extension, QVector<qint64> delivered, Completion done);
    void backlogs(std::function<void(QVector<ExtensionBacklog>, QString)> done);
    void manageReports(ExtensionReportGroup group, ExtensionConnectionRef current, qsizetype connections,
                       ExtensionReportAction action, Completion done);
    void correlateListen(ExtensionSessionListen correlation, Completion done);
    void listenForSession(QString extension, QString session,
                          std::function<void(std::optional<ExtensionSessionListen>, QString)> done);
    void connections(ExtensionConnectionOperation operation,
                     std::function<void(QVector<ExtensionStoredConnection>, QString)> done);
    void shutdown(std::function<void()> done);
private:
    class Worker;
    muzaiten::native::EventLoop *m_ownerLoop = nullptr;
    muzaiten::native::AliveGuard m_alive;
    muzaiten::native::EventLoop m_workerLoop;
    std::unique_ptr<Worker> m_worker;
    std::mutex m_stopMutex;
    bool m_closed = false;
    bool m_stopped = false;
    QVector<std::function<void()>> m_stopCallbacks;
    std::jthread m_workerThread;
};
