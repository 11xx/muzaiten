#pragma once

#include "core/AsyncResult.h"

#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>
#include <functional>
#include <memory>

// One shared cache and write queue per canonical database path and table.
// The application is the sole settings writer. An accepted edit is immediately
// visible to every facade; persisted/flushFinished report durable completion.
class SettingsMirror final : public QObject {
    Q_OBJECT
public:
    enum class Table { State, Library };
    static std::shared_ptr<SettingsMirror> acquire(const QString &path, Table table,
                                                   QHash<QString, QString> initialValues);
    ~SettingsMirror() override;
    QString setting(const QString &key, const QString &fallback = {}) const;
    QStringList settingKeys(const QString &prefix = {}) const;
    bool setSetting(const QString &key, const QString &value);
    bool removeSetting(const QString &key);
    Async::Revision revision() const;
    Async::Revision persistedRevision() const;
    // Accepted policy change; subsequent writes use the handed-off checkpoint
    // policy on their own connection. Failures arrive through writeFailed.
    bool disableAutoCheckpoint();
    void flush(QObject *context = nullptr, std::function<void(bool)> done = {});
    void releaseCacheMemory();
    void stop();

signals:
    void changed(QString key, QString value, bool removed);
    void persisted(quint64 revision);
    void writeFailed(quint64 revision, QString error);
    void flushFinished(quint64 revision, bool ok);
    void stopped();

private:
    SettingsMirror(QString path, Table table, QHash<QString, QString> values);
    class Impl;
    std::unique_ptr<Impl> m_impl;
};
