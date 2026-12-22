#pragma once

#include "core/AsyncResult.h"
#include "native/Signal.h"

#include <QHash>
#include <QString>
#include <QStringList>
#include <functional>
#include <memory>

// One shared cache and write queue per canonical database path and table.
// The application is the sole settings writer. An accepted edit is immediately
// visible to every facade; persisted/flushFinished report durable completion.
class SettingsMirror final {
public:
    enum class Table { State, Library };
    static std::shared_ptr<SettingsMirror> acquire(const QString &path, Table table,
                                                   QHash<QString, QString> initialValues);
    ~SettingsMirror();

    SettingsMirror(const SettingsMirror &) = delete;
    SettingsMirror &operator=(const SettingsMirror &) = delete;

    QString setting(const QString &key, const QString &fallback = {}) const;
    QStringList settingKeys(const QString &prefix = {}) const;
    bool setSetting(const QString &key, const QString &value);
    // Persists one setting durably on the writer thread before updating the
    // mirror cache. On failure, neither the cache nor the pending queue changes.
    void persistSetting(const QString &key, const QString &value,
                        muzaiten::native::AliveToken guard = {},
                        std::function<void(bool, QString)> done = {});
    bool removeSetting(const QString &key);
    Async::Revision revision() const;
    Async::Revision persistedRevision() const;
    // Accepted policy change; subsequent writes use the handed-off checkpoint
    // policy on their own connection. Failures arrive through writeFailed.
    bool disableAutoCheckpoint();
    void flush(muzaiten::native::AliveToken guard = {}, std::function<void(bool)> done = {});
    void releaseCacheMemory();
    void stop();

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    muzaiten::native::Signal<QString, QString, bool> changed;
    muzaiten::native::Signal<quint64> persisted;
    muzaiten::native::Signal<quint64, QString> writeFailed;
    muzaiten::native::Signal<quint64, bool> flushFinished;
    muzaiten::native::Signal<> stopped;

private:
    SettingsMirror(QString path, Table table, QHash<QString, QString> values);
    class Impl;
    muzaiten::native::AliveGuard m_alive;
    std::unique_ptr<Impl> m_impl;
};
