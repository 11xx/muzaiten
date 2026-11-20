#pragma once

#include "extensions/ExtensionTypes.h"
#include <QObject>
#include <chrono>
#include <functional>
#include <memory>

class SettingsStore;
namespace AppPaths { struct Profile; }
class MediaResolver;
struct PlaybackSessionEvent;

// All methods and callbacks run on the owning runtime thread.
class ExtensionHost final : public QObject {
    Q_OBJECT
public:
    struct Paths {
        QStringList manifestDirs;
        QString dataRoot, stateRoot, cacheRoot, outboxPath;
    };
    struct Timing {
        int maintenanceMs = 1000;
        int idleMs = 600000;
        int activeWorkMs = 300000;
        std::function<qint64()> wakeClock;
    };
    static Paths defaultPaths(const AppPaths::Profile &profile);
    ExtensionHost(Paths paths, SettingsStore &settings, QObject *parent = nullptr);
    ExtensionHost(Paths paths, SettingsStore &settings, Timing timing, QObject *parent = nullptr);
    ~ExtensionHost() override;
    QVector<ExtensionStatus> extensions() const;
    bool setEnabled(const QString &id, bool enabled, bool acknowledgeBacklog = false,
                    const QStringList &optionalGrants = {});
    QString lastError() const;
    Async::RequestId invokeAction(const QString &id, const QString &action, const QJsonObject &input,
                                  std::function<void(Async::Result<ActionResult>)> done);
    void cancel(Async::RequestId request);
    MediaResolver &resolver();
    void recordSessionEvent(const PlaybackSessionEvent &event);
    void shutdown(std::chrono::milliseconds budget, std::function<void(bool)> done);
    QJsonObject handleIpc(const QString &command, const QJsonObject &args);
signals:
    void extensionsChanged();
    void notice(QString message, int timeoutMs);
    // IPC invokes use this signal. The runtime applies queue-only semantics.
    void actionReady(ActionResult result);
private:
    class Impl;
    std::unique_ptr<Impl> d;
};
