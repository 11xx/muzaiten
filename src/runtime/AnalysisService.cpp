#include "runtime/AnalysisService.h"
#include "features/FeatureStoreLock.h"
#include "native/Fs.h"
#include "native/SqliteDb.h"
#include <QJsonDocument>
#include <QTimer>
#include <QVariant>
#include <algorithm>
#include <filesystem>
#include <memory>
#include <utility>

namespace {
constexpr qsizetype maximumLineBytes = 1024 * 1024;
constexpr qsizetype maximumDiagnosticBytes = 64 * 1024;

bool parseLegacyProgressLine(const QString &text, int &completedOut, int &totalOut,
                             bool &hasRate, double &rateOut, bool &hasEta, double &etaOut)
{
    const QStringList tokens = text.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (tokens.size() != 2 && tokens.size() != 5) return false;
    if (tokens.at(0) != QLatin1String("progress")) return false;
    const qsizetype slash = tokens.at(1).indexOf(QLatin1Char('/'));
    if (slash <= 0 || slash + 1 >= tokens.at(1).size()) return false;
    bool ok1 = false, ok2 = false;
    completedOut = tokens.at(1).left(slash).toInt(&ok1);
    totalOut = tokens.at(1).mid(slash + 1).toInt(&ok2);
    if (!ok1 || !ok2 || completedOut < 0 || totalOut < 0) return false;
    hasRate = false;
    hasEta = false;
    if (tokens.size() == 2) return true;
    if (!tokens.at(2).startsWith(QLatin1String("elapsed="))
        || !tokens.at(3).startsWith(QLatin1String("rate="))
        || !tokens.at(4).startsWith(QLatin1String("eta="))) {
        return false;
    }
    bool elapsedOk = false;
    (void)tokens.at(2).mid(8).toDouble(&elapsedOk);
    if (!elapsedOk) return false;
    const QString rateStr = tokens.at(3).mid(5);
    if (rateStr != QLatin1String("-")) {
        bool rateOk = false;
        rateOut = rateStr.toDouble(&rateOk);
        if (!rateOk) return false;
        hasRate = true;
    }
    const QString etaStr = tokens.at(4).mid(4);
    if (etaStr != QLatin1String("-")) {
        bool etaOk = false;
        etaOut = static_cast<double>(etaStr.toLongLong(&etaOk));
        if (!etaOk) return false;
        hasEta = true;
    }
    return true;
}

void checkpointFeaturesWalIfPresent(const QString &featuresPath)
{
    if (featuresPath.isEmpty()) return;
    std::error_code ec;
    const std::filesystem::path walFs((featuresPath + QStringLiteral("-wal")).toStdString());
    if (!std::filesystem::exists(walFs, ec) || std::filesystem::file_size(walFs, ec) == 0 || ec) return;
    const std::filesystem::path dbFs = std::filesystem::absolute(std::filesystem::path(featuresPath.toStdString()), ec).lexically_normal();
    if (!std::filesystem::is_regular_file(dbFs, ec)) return;
    const QString lockFile = FeatureStoreLock::lockPath(featuresPath);
    if (lockFile.isEmpty()) return;
    muzaiten::native::LockFile lock(std::filesystem::path(lockFile.toStdString()));
    if (!lock.tryLock()) return;
    muzaiten::native::SqliteOpenOptions opts;
    opts.readOnly = false;
    opts.createIfMissing = false;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 1000;
    auto opened = muzaiten::native::SqliteDb::open(dbFs, opts);
    if (opened) {
        auto &db = *opened;
        bool truncated = false;
        if (auto stmt = db.prepare("PRAGMA wal_checkpoint(TRUNCATE);")) {
            if (auto row = stmt->step(); row && *row && stmt->columnInt(0) == 0) {
                truncated = true;
            }
        }
        if (!truncated) {
            (void)db.exec("PRAGMA wal_checkpoint(PASSIVE);");
        }
        db.close();
    }
}
}
AnalysisService::AnalysisService(StoreFile database, StoreFile settings, QString featuresPath, QObject *parent)
    : QObject(parent), m_database(std::move(database)), m_settings(std::move(settings)), m_featuresPath(std::move(featuresPath)) {}
AnalysisService::~AnalysisService() { Q_ASSERT(idle()); }
bool AnalysisService::running() const { return m_process != nullptr || m_model != nullptr || m_waiting; }
bool AnalysisService::modelRunning() const { return m_model != nullptr; }
bool AnalysisService::idle() const { return m_processes.isEmpty() && !m_waiting; }
AnalysisStatus AnalysisService::status() const
{
    if (m_process != nullptr) {
        auto value = m_status;
        if (value.running && m_clock.isValid()) value.elapsedSecs = static_cast<double>(m_clock.elapsed()) / 1000.0;
        return value;
    }
    if (m_model != nullptr) {
        auto value = m_modelStatus;
        if (value.running && m_modelClock.isValid()) value.elapsedSecs = static_cast<double>(m_modelClock.elapsed()) / 1000.0;
        return value;
    }
    if (m_waiting) {
        AnalysisStatus waiting;
        waiting.running = true;
        waiting.phase = QStringLiteral("waiting");
        return waiting;
    }
    return {};
}
void AnalysisService::trackProcess(SemanticStatusProcess *process)
{
    m_processes.insert(process);
}
void AnalysisService::retireProcess(SemanticStatusProcess *process)
{
    QTimer::singleShot(0, this, [this, process] {
        if (!m_processes.remove(process)) return;
        process->deleteLater();
        maybeStopped();
    });
}
void AnalysisService::start(const QString &binary, int power)
{
    if (m_stopping) return;
    if (running()) { emit notice(QStringLiteral("Audio analysis is already running"),5000); return; }
    m_binary = binary; m_power = std::clamp(power,0,2);
    if (binary.isEmpty()) { emit notice(QStringLiteral("muzaiten was not found next to the app or on PATH"),8000); return; }
    if (m_indexes) {
        m_waiting = true;
        emit statusChanged(status());
        emit notice(QStringLiteral("Starting audio analysis..."), 0);
        return;
    }
    m_stdout.clear(); m_stderr.clear(); m_diagnostics.clear(); m_result = {}; m_status = {};
    static const char *const powers[] = {"background","balanced","turbo"};
    m_status.running = true; m_status.phase = QStringLiteral("files"); m_status.power = QString::fromLatin1(powers[m_power]);
    m_clock.start();
    auto *process = new SemanticStatusProcess(this);
    process->setCreateNewSession(false);
    m_process = process;
    trackProcess(process);
    process->onReadyReadStdout = [this, process] { if (process == m_process) readOutput(process, m_stdout, true); };
    process->onReadyReadStderr = [this, process] {
        if (process != m_process) return;
        m_stderr += process->readAllStandardError();
        for (qsizetype newline = m_stderr.indexOf('\n'); newline >= 0; newline = m_stderr.indexOf('\n')) {
            const auto line = m_stderr.left(newline); m_stderr.remove(0, newline + 1); handleLine(line, true);
        }
        if (m_stderr.size() > maximumLineBytes) m_stderr = m_stderr.right(maximumDiagnosticBytes);
    };
    process->onFinished = [this, process](int exitCode, SemanticStatusProcess::ExitStatus exitStatus) {
        if (process == m_process) finishAnalysis(exitCode, exitStatus);
        retireProcess(process);
    };
    process->onFailedToStart = [this, process](const QString &err) {
        if (process == m_process) {
            const QString failure = QStringLiteral("Audio analysis failed to start: %1").arg(err);
            m_process = nullptr; m_status = {}; m_restart = false;
            emit statusChanged(status()); emit finished({}, failure, false); emit notice(failure, 10000);
        }
        retireProcess(process);
    };
    process->setProgram(binary);
    process->setArguments({QStringLiteral("features"),QStringLiteral("refresh"),QStringLiteral("--library"),m_database.path(),QStringLiteral("--state"),m_settings.path(),QStringLiteral("--features"),m_featuresPath,
                           QStringLiteral("--power"),m_status.power,QStringLiteral("--progress=jsonl")});
    emit statusChanged(status());
    emit notice(QStringLiteral("Starting audio analysis..."),0);
    process->start();
}
void AnalysisService::cancel()
{
    const bool wasWaiting = std::exchange(m_waiting, false);
    bool canceledProcess = false;
    if (m_process) {
        m_status.cancelRequested = true;
        auto process = QPointer<SemanticStatusProcess>(m_process);
        process->terminate();
        const bool featurePhase = m_status.phase == QStringLiteral("scalar-features") || m_status.phase == QStringLiteral("features");
        const int grace = featurePhase ? 120000 : 3000;
        QTimer::singleShot(grace, this, [process] { if (process && process->state() != SemanticStatusProcess::NotRunning) process->kill(); });
        canceledProcess = true;
    }
    if (m_model) {
        m_modelStatus.cancelRequested = true;
        auto process = QPointer<SemanticStatusProcess>(m_model);
        process->terminate();
        QTimer::singleShot(3000, this, [process] { if (process && process->state() != SemanticStatusProcess::NotRunning) process->kill(); });
        canceledProcess = true;
    }
    if (wasWaiting || canceledProcess) {
        emit statusChanged(status());
        emit notice(canceledProcess ? QStringLiteral("Canceling analysis...")
                                    : QStringLiteral("Audio analysis canceled"), 4000);
    }
}
void AnalysisService::restartWithPower(int power)
{
    m_power = std::clamp(power,0,2);
    if (m_process) { m_restart = true; cancel(); }
}
void AnalysisService::setIndexMaintenanceRunning(bool value)
{
    m_indexes = value;
    if (!value && std::exchange(m_waiting,false) && !m_stopping) start(m_binary,m_power);
}
void AnalysisService::readOutput(SemanticStatusProcess *process, QByteArray &buffer, bool analysis)
{
    buffer += process->readAllStandardOutput();
    for (qsizetype newline = buffer.indexOf('\n'); newline >= 0; newline = buffer.indexOf('\n')) {
        const auto line = buffer.left(newline); buffer.remove(0,newline + 1); handleLine(line,analysis);
    }
    if (buffer.size() > maximumLineBytes) { buffer.clear(); process->kill(); emit notice(QStringLiteral("Analysis returned an oversized progress record"),10000); }
}
void AnalysisService::handleLine(const QByteArray &line, bool analysis)
{
    if (line.trimmed().isEmpty()) return;
    QJsonParseError error;
    const auto doc = QJsonDocument::fromJson(line,&error);
    if (error.error == QJsonParseError::NoError && doc.isObject()) {
        const auto event = doc.object();
        if (!analysis) {
            if (m_model != nullptr) {
                const QString phase = event.value(QStringLiteral("phase")).toString().trimmed().toLower();
                if (phase == QLatin1String("model-convert") || phase == QLatin1String("convert")) {
                    m_modelStatus.phase = QStringLiteral("model-convert");
                } else if (phase == QLatin1String("model-download") || phase == QLatin1String("download")) {
                    m_modelStatus.phase = QStringLiteral("model-download");
                } else if (!phase.isEmpty()) {
                    m_modelStatus.phase = phase;
                }
                m_modelStatus.progress = event;
                emit statusChanged(status());
            }
            emit semanticModelProgress(event);
            return;
        }
        const auto kind = event.value(QStringLiteral("event")).toString();
        if (kind == QStringLiteral("result")) { m_result = event.value(QStringLiteral("result")).toObject(); return; }
        if (kind == QStringLiteral("progress") || kind == QStringLiteral("phase")) {
            m_status.phase = event.value(QStringLiteral("phase")).toString(m_status.phase);
            m_status.progress = event;
            emit statusChanged(status()); return;
        }
    }
    if (!analysis) return;
    const QString text = QString::fromUtf8(line).trimmed();
    int completed = 0, total = 0;
    bool hasRate = false, hasEta = false;
    double rate = 0.0, eta = 0.0;
    if (parseLegacyProgressLine(text, completed, total, hasRate, rate, hasEta, eta)) {
        m_status.progress = {{QStringLiteral("completed"), completed}, {QStringLiteral("total"), total}};
        if (hasRate) m_status.progress.insert(QStringLiteral("rate"), rate);
        if (hasEta) m_status.progress.insert(QStringLiteral("eta_seconds"), eta);
        emit statusChanged(status()); return;
    }
    if (text == QStringLiteral("phase grouping") || text == QStringLiteral("phase features")) {
        m_status.phase = text.mid(6); m_status.progress = {}; emit statusChanged(status()); return;
    }
    m_diagnostics += line + '\n';
    if (m_diagnostics.size() > maximumDiagnosticBytes) m_diagnostics = m_diagnostics.right(maximumDiagnosticBytes);
}
void AnalysisService::finishAnalysis(int exitCode, SemanticStatusProcess::ExitStatus exitStatus)
{
    auto *process = m_process;
    if (!process) return;
    readOutput(process,m_stdout,true);
    m_stderr += process->readAllStandardError();
    for (const auto &line : m_stderr.split('\n')) handleLine(line,true);
    if (!m_stdout.isEmpty()) handleLine(m_stdout,true);
    const bool canceled = m_status.cancelRequested || m_result.value(QStringLiteral("canceled")).toBool();
    QString error;
    if (!canceled && (exitStatus != SemanticStatusProcess::NormalExit || exitCode != 0)) {
        error = QString::fromUtf8(m_diagnostics).trimmed().right(240);
        if (error.isEmpty()) error = QStringLiteral("exit code %1").arg(exitCode);
    } else if (!canceled && m_result.isEmpty()) error = QStringLiteral("Audio analysis finished but returned invalid JSON");
    const bool restart = std::exchange(m_restart,false) && !m_stopping;
    if (!m_stopping && !restart && !canceled && error.isEmpty())
        checkpointFeaturesWalIfPresent(m_featuresPath);
    m_process = nullptr; m_status = {};
    emit statusChanged(status()); emit finished(m_result,error,canceled);
    if (restart) start(m_binary,m_power);
}
bool AnalysisService::requestSemanticStatus(const QString &binary, quint64 generation)
{
    if (m_stopping || generation <= m_semanticGeneration) return false;
    cancelSemanticStatus();
    m_semanticGeneration = generation;
    if (binary.isEmpty()) {
        emit semanticStatusFinished(generation, {}, QStringLiteral("muzaiten was not found"));
        return true;
    }
    auto *process = new SemanticStatusProcess(this);
    process->setObjectName(QStringLiteral("semantic.status.process"));
    process->setProperty("generation", QVariant::fromValue(generation));
    m_semantic = process;
    trackProcess(process);
    auto bytes = std::make_shared<QByteArray>();
    auto failure = std::make_shared<QString>();
    auto *timeout = new QTimer(process);
    timeout->setObjectName(QStringLiteral("semantic.status.timeout"));
    timeout->setSingleShot(true);
    timeout->setInterval(45'000);
    m_semanticTimeout = timeout;
    process->onReadyReadStdout = [this, process, generation, bytes, failure] {
        if (m_semantic != process || m_semanticGeneration != generation) {
            process->readAllStandardOutput();
            return;
        }
        *bytes += process->readAllStandardOutput();
        if (bytes->size() > maximumLineBytes) {
            bytes->clear();
            *failure = QStringLiteral("Semantic provider status response is too large");
            process->cancel();
        }
    };
    process->onFinished = [this, process, generation, bytes, failure](int code, SemanticStatusProcess::ExitStatus state) {
        if (m_semantic == process && m_semanticGeneration == generation) {
            if (m_semanticTimeout) m_semanticTimeout->stop();
            m_semanticTimeout = nullptr;
            m_semantic = nullptr;
            *bytes += process->readAllStandardOutput();
            QJsonParseError parse;
            const auto doc = QJsonDocument::fromJson(*bytes, &parse);
            const auto semantic = doc.object().value(QStringLiteral("semantic")).toObject();
            QString error = *failure;
            if (error.isEmpty() && (bytes->size() > maximumLineBytes || state != SemanticStatusProcess::NormalExit || code != 0
                                   || parse.error != QJsonParseError::NoError || semantic.isEmpty()))
                error = QStringLiteral("Semantic provider status check failed");
            emit semanticStatusFinished(generation, error.isEmpty() ? semantic : QJsonObject{}, error);
        }
        retireProcess(process);
    };
    process->onFailedToStart = [this, process, generation](const QString &err) {
        if (m_semantic == process && m_semanticGeneration == generation) {
            if (m_semanticTimeout) m_semanticTimeout->stop();
            m_semanticTimeout = nullptr;
            m_semantic = nullptr;
            emit semanticStatusFinished(generation, {},
                QStringLiteral("Could not start semantic provider status: %1").arg(err));
        }
        retireProcess(process);
    };
    connect(timeout, &QTimer::timeout, this, [this, process, generation] {
        if (m_semantic != process || m_semanticGeneration != generation) return;
        cancelSemanticStatus(generation);
        emit semanticStatusFinished(generation, {},
            QStringLiteral("Semantic provider status check timed out after 45 seconds"));
    });
    process->setProgram(binary);
    process->setArguments({QStringLiteral("features"), QStringLiteral("status"), QStringLiteral("--semantic-only"), QStringLiteral("--state"), m_settings.path(), QStringLiteral("--json")});
    timeout->start();
    process->start();
    return true;
}

bool AnalysisService::semanticStatusRunning(quint64 generation) const
{
    return m_semantic && (generation == 0 || generation == m_semanticGeneration);
}

void AnalysisService::cancelSemanticStatus(quint64 generation)
{
    if (generation != 0 && generation != m_semanticGeneration) return;
    if (m_semanticTimeout) m_semanticTimeout->stop();
    m_semanticTimeout = nullptr;
    auto process = m_semantic;
    m_semantic = nullptr;
    if (process) process->cancel();
}

void AnalysisService::downloadSemanticModel(const QString &binary, const QString &components)
{
    if (m_stopping || m_model) { emit notice(QStringLiteral("Semantic model download is already running"),5000); return; }
    if (binary.isEmpty()) { emit semanticModelFinished(QStringLiteral("muzaiten was not found")); return; }
    auto *process = new SemanticStatusProcess(this);
    process->setCreateNewSession(false);
    m_model = process;
    trackProcess(process);
    m_modelOutput.clear(); m_modelError.clear();
    m_modelStatus = {};
    m_modelStatus.running = true;
    m_modelStatus.phase = QStringLiteral("model-download");
    m_modelClock.start();
    process->onReadyReadStdout = [this, process] { if (m_model == process) readOutput(process, m_modelOutput, false); };
    process->onReadyReadStderr = [this, process] {
        m_modelError += process->readAllStandardError();
        if (m_modelError.size() > maximumDiagnosticBytes) m_modelError = m_modelError.right(maximumDiagnosticBytes);
    };
    process->onFinished = [this, process](int code, SemanticStatusProcess::ExitStatus state) {
        if (m_model == process) {
            readOutput(process, m_modelOutput, false);
            if (!m_modelOutput.isEmpty()) handleLine(m_modelOutput, false);
            m_modelError += process->readAllStandardError();
            const bool canceled = m_modelStatus.cancelRequested;
            m_model = nullptr;
            m_modelStatus = {};
            QString failure;
            if (canceled) {
                failure = QStringLiteral("Semantic model download canceled");
            } else if (state != SemanticStatusProcess::NormalExit || code != 0) {
                failure = QString::fromUtf8(m_modelError).trimmed().left(240);
                if (failure.isEmpty()) failure = QStringLiteral("exit code %1").arg(code);
            }
            emit statusChanged(status());
            emit semanticModelFinished(failure);
        }
        retireProcess(process);
    };
    process->onFailedToStart = [this, process](const QString &err) {
        if (m_model == process) {
            m_model = nullptr;
            m_modelStatus = {};
            emit statusChanged(status());
            emit semanticModelFinished(err);
        }
        retireProcess(process);
    };
    process->setProgram(binary);
    process->setArguments({QStringLiteral("features"),QStringLiteral("model"),QStringLiteral("download"),QStringLiteral("--state"),m_settings.path(),
                           QStringLiteral("--features"),m_featuresPath,QStringLiteral("--components"),components,QStringLiteral("--progress=jsonl")});
    emit statusChanged(status());
    emit notice(QStringLiteral("Starting semantic model download..."), 0);
    emit semanticModelProgress({});
    process->start();
}
void AnalysisService::shutdown()
{
    if (m_stopping) return;
    m_stopping = true; m_restart = false; m_waiting = false; cancel(); cancelSemanticStatus();
    for (auto *process : std::as_const(m_processes)) {
        process->terminate();
        auto guard = QPointer<SemanticStatusProcess>(process);
        QTimer::singleShot(3000, process, [guard] { if (guard && guard->state() != SemanticStatusProcess::NotRunning) guard->kill(); });
    }
    maybeStopped();
}
void AnalysisService::maybeStopped() { if (m_stopping && idle()) emit stopped(); }
