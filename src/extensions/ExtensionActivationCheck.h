#pragma once

#include "extensions/ExtensionManifest.h"
#include <QByteArrayView>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QString>
#include <functional>
#include <memory>

class QTemporaryDir;
class QTimer;

struct ExtensionActivationCheckResult {
    enum class Outcome { Passed, Deferred, Failed, Canceled };
    Outcome outcome = Outcome::Failed;
    QString reason;
    QString rollbackReason;
    QString playerRevision;
    int exitCode = -1;
};

class ExtensionActivationCheckRunner final : public QObject {
    Q_OBJECT
public:
    explicit ExtensionActivationCheckRunner(QObject *parent = nullptr);
    ~ExtensionActivationCheckRunner() override;

    static ExtensionActivationCheckResult parseOutput(int exitCode, QProcess::ExitStatus exitStatus,
                                                      QByteArrayView stdoutBytes);

    void start(const QString &executable, const ExtensionActivationCheck &check,
               int timeoutOverrideMs, std::function<void(ExtensionActivationCheckResult)> done);
    void cancel();
    bool running() const { return m_running; }

private:
    void killProcessGroup();
    void complete(ExtensionActivationCheckResult result);

    QPointer<QProcess> m_process;
    QTimer *m_timer = nullptr;
    std::unique_ptr<QTemporaryDir> m_tempDir;
    QByteArray m_stdout;
    qint64 m_processGroupId = 0;
    bool m_running = false;
    bool m_timedOut = false;
    bool m_stdoutOverflow = false;
    bool m_canceled = false;
    std::function<void(ExtensionActivationCheckResult)> m_done;
};
