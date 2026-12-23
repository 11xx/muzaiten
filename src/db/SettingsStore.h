#pragma once

#include "native/SqliteDb.h"

#include <memory>
#include <string>
#include <unordered_map>

class SettingsMirror;

// A minimal key/value SQLite store for persistent UI/view + session state, kept
// separate from the library database so it lives under XDG_STATE_HOME and can be
// reset (or let go) independently of the music library data. Carries its own
// schema version in a `meta` table; initialization validates supported versions
// and commits schema changes atomically.
class SettingsStore final {
public:
    struct PreparedOpen {
        std::string path;
        bool ready = false;
        std::string lastError;
        muzaiten::native::SqliteDb db;
        std::unordered_map<std::string, std::string> values;
    };

    static PreparedOpen openStorage(const std::string &path);

    static constexpr int currentSchemaVersion = 1;
    explicit SettingsStore(const std::string &path);
    explicit SettingsStore(PreparedOpen prepared);
    explicit SettingsStore(std::shared_ptr<SettingsMirror> mirror);
    std::shared_ptr<SettingsMirror> mirror() const { return m_mirror; }
    ~SettingsStore();

    SettingsStore(const SettingsStore &) = delete;
    SettingsStore &operator=(const SettingsStore &) = delete;

    bool isOpen() const;
    std::string lastError() const { return m_lastError; }
    void releaseCacheMemory();
    // Stops commits on this connection from checkpointing the WAL, for a
    // store that a WalCheckpointer checkpoints from its own thread.
    bool disableAutoCheckpoint();
    std::string setting(const std::string &key, const std::string &fallback = {}) const;
    bool setSetting(const std::string &key, const std::string &value);
    bool removeSetting(const std::string &key);

private:
    bool m_ready = false;
    std::string m_lastError;
    muzaiten::native::SqliteDb m_db;
    std::shared_ptr<SettingsMirror> m_mirror;
};
