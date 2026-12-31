#pragma once

#include "extensions/ExtensionTypes.h"
#include "native/EventLoop.h"
#include "native/Json.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace muzaiten::native {
class SqliteDb;
}

struct ExtensionReportGroup {
    std::string extension, connection;
    std::int64_t count = 0, oldestMs = 0, lastSequence = 0, visible = 0, oldestVisibleMs = 0;
    bool operator==(const ExtensionReportGroup &) const = default;
};
enum class ExtensionReportAction { ValidateRetry, Hide, Discard };
struct ExtensionBacklog {
    std::string extension;
    std::int64_t count = 0, oldestMs = 0;
    std::vector<ExtensionReportGroup> groups;
};
struct ExtensionOutboxEvent {
    std::int64_t sequence = 0;
    muzaiten::native::Json data = muzaiten::native::Json::object();
    std::string connectionId;
    std::int64_t connectionGeneration = 0;
    std::string occurrenceId;
    std::string leaseId;
    std::string listenId;
};
struct ExtensionSessionListen {
    std::string extension;
    std::string session;
    std::string listenId;
    std::string recordingId;
    std::string occurrenceId;
    std::string connectionId;
    std::int64_t createdMs = 0;
};
struct ExtensionCredentialSlot {
    std::string fingerprint;
    std::string name;
    ExtensionSecretBackend backend;
    bool operator==(const ExtensionCredentialSlot &) const = default;
};
struct ExtensionStoredConnection {
    std::string extension;
    std::string fingerprint;
    ExtensionConnectionStatus status;
    bool removed = false;
    std::string accountHash;
    std::string credentialFingerprint;
    bool legacyCredentials = false;
    std::vector<std::string> legacySlotNames;
    std::vector<ExtensionCredentialSlot> credentials;
};
struct ExtensionConnectionOperation {
    enum class Kind { Load, Open, Remove, Work, ConsumeWake, MigrateFingerprint, RegisterCredentials, IndexLegacyCredentials, ForgetCredential };
    Kind kind = Kind::Load;
    std::string extension;
    std::string fingerprint, newFingerprint, accountHash;
    ExtensionConnectionRef ref;
    std::optional<ExtensionConnectionRef> reopenOnly;
    ExtensionWorkStatus work;
    std::vector<ExtensionCredentialSlot> credentials;
    bool allowAfterRemoval = false;
    bool completeLegacyIndex = false;
    std::function<bool()> stillRequested;
};
// The SQLite connection and every durable write belong to a dedicated worker.
class ExtensionOutbox final {
public:
    static constexpr int currentSchemaVersion = 5;
    using Completion = std::function<void(bool, std::string)>;
    using MigrationHook = std::function<bool(muzaiten::native::SqliteDb &)>;
    explicit ExtensionOutbox(std::string path, muzaiten::native::EventLoop *ownerLoop = nullptr);
    ~ExtensionOutbox();

    ExtensionOutbox(const ExtensionOutbox &) = delete;
    ExtensionOutbox &operator=(const ExtensionOutbox &) = delete;
    // Test-only hook invoked inside the migration transaction before commit
    // verification so negative controls can verify faulty migrations fail and roll back.
    void setMigrationTestHook(MigrationHook hook);
    void initialize(Completion done);
    void append(std::string extension, muzaiten::native::Json data, Completion done);
    void pending(std::string extension, std::int64_t after, int limit,
                 std::function<void(std::vector<ExtensionOutboxEvent>, std::string)> done);
    void pendingForConnection(std::string extension, std::string connectionId, bool allowLegacy, std::int64_t after, int limit,
                              std::function<void(std::vector<ExtensionOutboxEvent>, std::string)> done);
    void acknowledge(std::string extension, std::vector<std::int64_t> delivered, Completion done);
    // Commits a write that changes no report, to learn whether reports can be saved.
    void checkWritable(Completion done);
    void backlogs(std::function<void(std::vector<ExtensionBacklog>, std::string)> done);
    void manageReports(ExtensionReportGroup group, ExtensionConnectionRef current, std::size_t connections,
                       ExtensionReportAction action, Completion done);
    void correlateListen(ExtensionSessionListen correlation, Completion done);
    void listenForSession(std::string extension, std::string session,
                          std::function<void(std::optional<ExtensionSessionListen>, std::string)> done);
    void connections(ExtensionConnectionOperation operation,
                     std::function<void(std::vector<ExtensionStoredConnection>, std::string)> done);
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
    std::vector<std::function<void()>> m_stopCallbacks;
    std::jthread m_workerThread;
};
