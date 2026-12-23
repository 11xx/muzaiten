#pragma once

#include "core/AsyncResult.h"
#include "native/Signal.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

// One shared cache and write queue per canonical database path and table.
// The application is the sole settings writer. An accepted edit is immediately
// visible to every facade; persisted/flushFinished report durable completion.
class SettingsMirror final {
public:
    enum class Table { State, Library };
    static std::shared_ptr<SettingsMirror> acquire(const std::string &path, Table table,
                                                   std::unordered_map<std::string, std::string> initialValues);
    ~SettingsMirror();

    SettingsMirror(const SettingsMirror &) = delete;
    SettingsMirror &operator=(const SettingsMirror &) = delete;

    std::string setting(const std::string &key, const std::string &fallback = {}) const;
    std::vector<std::string> settingKeys(const std::string &prefix = {}) const;
    bool setSetting(const std::string &key, const std::string &value);
    // Persists one setting durably on the writer thread before updating the
    // mirror cache. On failure, neither the cache nor the pending queue changes.
    void persistSetting(const std::string &key, const std::string &value,
                        muzaiten::native::AliveToken guard = {},
                        std::function<void(bool, std::string)> done = {});
    bool removeSetting(const std::string &key);
    Async::Revision revision() const;
    Async::Revision persistedRevision() const;
    // Accepted policy change; subsequent writes use the handed-off checkpoint
    // policy on their own connection. Failures arrive through writeFailed.
    bool disableAutoCheckpoint();
    void flush(muzaiten::native::AliveToken guard = {}, std::function<void(bool)> done = {});
    void releaseCacheMemory();
    void stop();

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    muzaiten::native::Signal<std::string, std::string, bool> changed;
    muzaiten::native::Signal<std::uint64_t> persisted;
    muzaiten::native::Signal<std::uint64_t, std::string> writeFailed;
    muzaiten::native::Signal<std::uint64_t, bool> flushFinished;
    muzaiten::native::Signal<> stopped;

private:
    SettingsMirror(std::string path, Table table, std::unordered_map<std::string, std::string> values);
    class Impl;
    muzaiten::native::AliveGuard m_alive;
    std::unique_ptr<Impl> m_impl;
};
