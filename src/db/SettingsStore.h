#pragma once

#include <QSqlDatabase>
#include <QString>
#include <memory>

class SettingsMirror;

// A minimal key/value SQLite store for persistent UI/view + session state, kept
// separate from the library database so it lives under XDG_STATE_HOME and can be
// reset (or let go) independently of the music library data. Carries its own
// schema version in a `meta` table; initialization validates supported versions
// and commits schema changes atomically.
class SettingsStore final {
public:
    static constexpr int currentSchemaVersion = 1;
    explicit SettingsStore(const QString &path);
    explicit SettingsStore(std::shared_ptr<SettingsMirror> mirror);
    std::shared_ptr<SettingsMirror> mirror() const { return m_mirror; }
    ~SettingsStore();

    SettingsStore(const SettingsStore &) = delete;
    SettingsStore &operator=(const SettingsStore &) = delete;

    bool isOpen() const;
    QString lastError() const { return m_lastError; }
    void releaseCacheMemory();
    // Stops commits on this connection from checkpointing the WAL, for a
    // store that a WalCheckpointer checkpoints from its own thread.
    bool disableAutoCheckpoint();
    QString setting(const QString &key, const QString &fallback = {}) const;
    bool setSetting(const QString &key, const QString &value);
    bool removeSetting(const QString &key);

private:
    bool m_ready = false;
    QString m_lastError;
    QString m_connectionName;
    QSqlDatabase m_db;
    std::shared_ptr<SettingsMirror> m_mirror;
};
