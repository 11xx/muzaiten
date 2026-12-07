#include "extensions/ExtensionActivationCheck.h"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSet>
#include <QStringDecoder>
#include <QTemporaryDir>
#include <QTimer>

#ifdef Q_OS_UNIX
#include <csignal>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {
using namespace Qt::StringLiterals;

constexpr qsizetype maxStdoutBytes = 64 * 1024;

bool isAllowedDeferredReason(const QString &reason)
{
    static const QSet<QString> allowed{
        u"offline"_s,
        u"upstream_unavailable"_s,
        u"player_js_missing"_s,
        u"http_timeout"_s,
    };
    return allowed.contains(reason);
}

ExtensionActivationCheckResult protocolFailure(int exitCode)
{
    return {ExtensionActivationCheckResult::Outcome::Failed, u"protocol_error"_s,
            u"self_check_protocol_error"_s, {}, exitCode};
}

bool makePrivateDirectory(const QString &path)
{
    if (!QDir().mkpath(path)) return false;
#ifdef Q_OS_UNIX
    return ::chmod(QFile::encodeName(path).constData(), 0700) == 0;
#else
    return true;
#endif
}
} // namespace

ExtensionActivationCheckRunner::ExtensionActivationCheckRunner(QObject *parent)
    : QObject(parent), m_timer(new QTimer(this))
{
    m_timer->setSingleShot(true);
    connect(m_timer, &QTimer::timeout, this, [this] {
        if (!m_running || m_canceled) return;
        m_timedOut = true;
        killProcessGroup();
    });
}

ExtensionActivationCheckRunner::~ExtensionActivationCheckRunner()
{
    m_done = {};
    cancel();
}

ExtensionActivationCheckResult ExtensionActivationCheckRunner::parseOutput(
    int exitCode, QProcess::ExitStatus exitStatus, QByteArrayView stdoutBytes)
{
    if (exitStatus != QProcess::NormalExit) {
        return {ExtensionActivationCheckResult::Outcome::Failed, u"crashed"_s,
                u"self_check_crashed"_s, {}, exitCode};
    }
    if (stdoutBytes.isEmpty() || stdoutBytes.size() > maxStdoutBytes)
        return protocolFailure(exitCode);

    QStringDecoder decoder(QStringDecoder::Utf8, QStringConverter::Flag::Stateless);
    [[maybe_unused]] const QString decoded = decoder.decode(stdoutBytes);
    if (decoder.hasError()) return protocolFailure(exitCode);

    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(
        QByteArray::fromRawData(stdoutBytes.data(), stdoutBytes.size()), &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject())
        return protocolFailure(exitCode);

    const QJsonObject obj = doc.object();
    const QJsonValue versionVal = obj.value(u"v"_s);
    if (!versionVal.isDouble() || versionVal.toDouble() != 1.0)
        return protocolFailure(exitCode);

    const QJsonValue statusVal = obj.value(u"status"_s);
    const QJsonValue reasonVal = obj.value(u"reason"_s);
    if (!statusVal.isString() || !reasonVal.isString())
        return protocolFailure(exitCode);

    const QString status = statusVal.toString();
    const QString reason = reasonVal.toString();
    static const QRegularExpression reasonPattern(u"\\A[a-z0-9_]{1,64}\\z"_s);
    if (!reasonPattern.match(reason).hasMatch())
        return protocolFailure(exitCode);

    QString playerRevision;
    const QJsonValue revisionVal = obj.value(u"player_revision"_s);
    if (revisionVal.isString()) {
        static const QRegularExpression revPattern(u"\\A[A-Za-z0-9._-]{1,64}\\z"_s);
        const QString rev = revisionVal.toString();
        if (revPattern.match(rev).hasMatch()) playerRevision = rev;
    }

    if (exitCode == 0) {
        if (status != u"ok"_s) return protocolFailure(exitCode);
        return {ExtensionActivationCheckResult::Outcome::Passed, reason, {}, playerRevision, exitCode};
    }
    if (exitCode == 75) {
        if (status != u"deferred"_s || !isAllowedDeferredReason(reason))
            return protocolFailure(exitCode);
        return {ExtensionActivationCheckResult::Outcome::Deferred, reason, {}, playerRevision, exitCode};
    }
    if (status != u"failed"_s) return protocolFailure(exitCode);
    return {ExtensionActivationCheckResult::Outcome::Failed, reason,
            u"self_check_"_s + reason, playerRevision, exitCode};
}

void ExtensionActivationCheckRunner::start(const QString &executable, const ExtensionActivationCheck &check,
                                           int timeoutOverrideMs,
                                           std::function<void(ExtensionActivationCheckResult)> done)
{
    if (m_running) cancel();
    m_done = std::move(done);
    m_stdout.clear();
    m_processGroupId = 0;
    m_timedOut = false;
    m_stdoutOverflow = false;
    m_canceled = false;

    if (!check.declared || executable.isEmpty()) {
        complete({ExtensionActivationCheckResult::Outcome::Failed, u"launch_failed"_s,
                  u"self_check_launch_failed"_s, {}, -1});
        return;
    }

    m_tempDir = std::make_unique<QTemporaryDir>();
    if (!m_tempDir->isValid()) {
        m_tempDir.reset();
        complete({ExtensionActivationCheckResult::Outcome::Failed, u"launch_failed"_s,
                  u"self_check_launch_failed"_s, {}, -1});
        return;
    }

    const QString root = m_tempDir->path();
    const QString homeDir = m_tempDir->filePath(u"home"_s);
    const QString dataDir = m_tempDir->filePath(u"data"_s);
    const QString stateDir = m_tempDir->filePath(u"state"_s);
    const QString cacheDir = m_tempDir->filePath(u"cache"_s);
    const QString tmpDir = m_tempDir->filePath(u"tmp"_s);
    if (!makePrivateDirectory(root) || !makePrivateDirectory(homeDir) || !makePrivateDirectory(dataDir)
        || !makePrivateDirectory(stateDir) || !makePrivateDirectory(cacheDir) || !makePrivateDirectory(tmpDir)) {
        m_tempDir.reset();
        complete({ExtensionActivationCheckResult::Outcome::Failed, u"launch_failed"_s,
                  u"self_check_launch_failed"_s, {}, -1});
        return;
    }

    auto *process = new QProcess(this);
    m_process = process;
    m_running = true;

    QProcessEnvironment environment;
    environment.insert(u"PATH"_s, u"/usr/bin:/bin"_s);
    environment.insert(u"LC_ALL"_s, u"C.UTF-8"_s);
    environment.insert(u"LANG"_s, u"C.UTF-8"_s);
    environment.insert(u"TZ"_s, u"UTC"_s);
    environment.insert(u"HOME"_s, homeDir);
    environment.insert(u"TMPDIR"_s, tmpDir);
    environment.insert(u"XDG_DATA_HOME"_s, dataDir);
    environment.insert(u"XDG_STATE_HOME"_s, stateDir);
    environment.insert(u"XDG_CACHE_HOME"_s, cacheDir);
    environment.insert(u"XDG_CONFIG_HOME"_s, homeDir);
    environment.insert(u"MUZAITEN_EXTENSION_DATA_DIR"_s, dataDir);
    environment.insert(u"MUZAITEN_EXTENSION_STATE_DIR"_s, stateDir);
    environment.insert(u"MUZAITEN_EXTENSION_CACHE_DIR"_s, cacheDir);
#ifdef MUZAITEN_RELEASE_FIXTURES
    const QString fixtureBaseUrl = qEnvironmentVariable("MUZAITEN_FIXTURE_SELF_CHECK_BASE_URL");
    static const QRegularExpression loopbackUrl(u"\\Ahttp://127\\.0\\.0\\.1:([0-9]{1,5})\\z"_s);
    if (const auto match = loopbackUrl.match(fixtureBaseUrl); match.hasMatch()) {
        bool portOk = false;
        const int port = match.captured(1).toInt(&portOk);
        if (portOk && port >= 1 && port <= 65535)
            environment.insert(u"MUZAITEN_FIXTURE_SELF_CHECK_BASE_URL"_s, fixtureBaseUrl);
    }
#endif
    process->setProcessEnvironment(environment);
    process->setWorkingDirectory(dataDir);
    process->setStandardInputFile(QProcess::nullDevice());
    process->setProgram(executable);
    process->setArguments(check.arguments);
#ifdef Q_OS_UNIX
    process->setChildProcessModifier([] {
        ::setpgid(0, 0);
    });
#endif

    connect(process, &QProcess::started, this, [this, process] {
        if (m_process != process) return;
#ifdef Q_OS_UNIX
        const qint64 pid = process->processId();
        if (pid > 0) m_processGroupId = pid;
#endif
        process->closeWriteChannel();
    });
    connect(process, &QProcess::readyReadStandardOutput, this, [this, process] {
        if (m_process != process || !m_running) return;
        const QByteArray chunk = process->readAllStandardOutput();
        if (m_stdoutOverflow) return;
        if (m_stdout.size() + chunk.size() > maxStdoutBytes) {
            m_stdoutOverflow = true;
            m_stdout.clear();
            killProcessGroup();
            return;
        }
        m_stdout.append(chunk);
    });
    connect(process, &QProcess::readyReadStandardError, this, [process] {
        (void)process->readAllStandardError();
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (m_process != process || !m_running || error != QProcess::FailedToStart) return;
        complete({ExtensionActivationCheckResult::Outcome::Failed, u"launch_failed"_s,
                  u"self_check_launch_failed"_s, {}, -1});
    });
    connect(process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this,
            [this, process](int exitCode, QProcess::ExitStatus exitStatus) {
        if (m_process != process || !m_running) return;
        const QByteArray remaining = process->readAllStandardOutput();
        (void)process->readAllStandardError();
        // Terminate any surviving grandchildren in the child's process group
        // before parsing output or tearing down the temporary directories.
        killProcessGroup();
        m_processGroupId = 0;
        if (!m_stdoutOverflow) {
            if (m_stdout.size() + remaining.size() > maxStdoutBytes) {
                m_stdoutOverflow = true;
                m_stdout.clear();
            } else {
                m_stdout.append(remaining);
            }
        }
        if (m_canceled) {
            complete({ExtensionActivationCheckResult::Outcome::Canceled, u"canceled"_s, {}, {}, exitCode});
            return;
        }
        if (m_timedOut) {
            complete({ExtensionActivationCheckResult::Outcome::Failed, u"timeout"_s,
                      u"self_check_timeout"_s, {}, exitCode});
            return;
        }
        if (m_stdoutOverflow) {
            complete(protocolFailure(exitCode));
            return;
        }
        complete(parseOutput(exitCode, exitStatus, m_stdout));
    });

    const int effectiveTimeoutMs = timeoutOverrideMs > 0 ? timeoutOverrideMs : check.timeoutMs;
    m_timer->start(effectiveTimeoutMs);
    process->start();
#ifdef Q_OS_UNIX
    if (m_process == process) {
        const qint64 pid = process->processId();
        if (pid > 0) m_processGroupId = pid;
    }
#endif
}

void ExtensionActivationCheckRunner::killProcessGroup()
{
#ifdef Q_OS_UNIX
    qint64 pgid = m_processGroupId;
    if (pgid <= 0 && m_process) pgid = m_process->processId();
    if (pgid > 0 && pgid != static_cast<qint64>(::getpid()) && pgid != static_cast<qint64>(::getpgrp())) {
        ::kill(-static_cast<pid_t>(pgid), SIGKILL);
    }
#endif
    if (m_process && m_process->state() != QProcess::NotRunning) {
        m_process->kill();
    }
}

void ExtensionActivationCheckRunner::cancel()
{
    m_timer->stop();
    const bool wasRunning = m_running;
    m_running = false;
    m_canceled = true;
    if (m_process) {
        QProcess *process = m_process;
        m_process = nullptr;
        process->disconnect(this);
#ifdef Q_OS_UNIX
        const qint64 pgid = m_processGroupId > 0 ? m_processGroupId : process->processId();
        if (pgid > 0 && pgid != static_cast<qint64>(::getpid()) && pgid != static_cast<qint64>(::getpgrp())) {
            ::kill(-static_cast<pid_t>(pgid), SIGKILL);
        }
#endif
        if (process->state() != QProcess::NotRunning) {
            process->kill();
            process->waitForFinished(250);
        }
        if (process->state() == QProcess::NotRunning) {
            delete process;
        } else {
            process->setParent(nullptr);
            connect(process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
                    process, &QObject::deleteLater);
            process->kill();
        }
    } else if (m_processGroupId > 0) {
#ifdef Q_OS_UNIX
        if (m_processGroupId != static_cast<qint64>(::getpid())
            && m_processGroupId != static_cast<qint64>(::getpgrp())) {
            ::kill(-static_cast<pid_t>(m_processGroupId), SIGKILL);
        }
#endif
    }
    m_processGroupId = 0;
    m_stdout.clear();
    m_tempDir.reset();
    auto done = std::exchange(m_done, {});
    if (wasRunning && done) {
        done({ExtensionActivationCheckResult::Outcome::Canceled, u"canceled"_s, {}, {}, -1});
    }
}

void ExtensionActivationCheckRunner::complete(ExtensionActivationCheckResult result)
{
    m_timer->stop();
    m_running = false;
    killProcessGroup();
    m_processGroupId = 0;
    if (m_process) {
        QProcess *process = m_process;
        m_process = nullptr;
        process->disconnect(this);
        process->deleteLater();
    }
    m_stdout.clear();
    m_tempDir.reset();
    auto done = std::exchange(m_done, {});
    if (done) done(std::move(result));
}
