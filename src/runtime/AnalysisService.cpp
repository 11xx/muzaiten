#include "runtime/AnalysisService.h"
#include "features/FeatureStoreLock.h"
#include "runtime/SemanticStatusProcess.h"
#include <QFileInfo>
#include <QJsonDocument>
#include <QLockFile>
#include <QRegularExpression>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTimer>
#include <QUrl>
#include <QUuid>
#include <QVariant>
#include <algorithm>
#include <memory>
#include <utility>

namespace {
constexpr qsizetype maximumLineBytes = 1024 * 1024;
constexpr qsizetype maximumDiagnosticBytes = 64 * 1024;

void checkpointFeaturesWalIfPresent(const QString &featuresPath)
{
    if (featuresPath.isEmpty()) return;
    const QFileInfo walInfo(featuresPath + QStringLiteral("-wal"));
    if (!walInfo.exists() || walInfo.size() <= 0) return;
    const QFileInfo info(featuresPath);
    if (!info.exists() || !info.isFile()) return;
    const QString lockFile = FeatureStoreLock::lockPath(featuresPath);
    if (lockFile.isEmpty()) return;
    QLockFile lock(lockFile);
    if (!lock.tryLock(0)) return;
    const QString connectionName = QStringLiteral("muzaiten-feature-checkpoint-%1")
        .arg(QUuid::createUuid().toString(QUuid::Id128));
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
        db.setDatabaseName(QUrl::fromLocalFile(info.absoluteFilePath()).toString(QUrl::FullyEncoded)
            + QStringLiteral("?mode=rw"));
        db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_URI;QSQLITE_BUSY_TIMEOUT=1000"));
        if (db.open()) {
            QSqlQuery checkpoint(db);
            if (!checkpoint.exec(QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)"))
                || !checkpoint.next() || checkpoint.value(0).toInt() != 0) {
                QSqlQuery passive(db);
                (void)passive.exec(QStringLiteral("PRAGMA wal_checkpoint(PASSIVE)"));
            }
            db.close();
        }
    }
    QSqlDatabase::removeDatabase(connectionName);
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
void AnalysisService::trackProcess(QProcess *process)
{
    m_processes.insert(process);
    auto retire = [this,process] {
        QTimer::singleShot(0,this,[this,process] {
            if (!m_processes.remove(process)) return;
            process->deleteLater();
            maybeStopped();
        });
    };
    connect(process,qOverload<int,QProcess::ExitStatus>(&QProcess::finished),this,retire);
    connect(process,&QProcess::errorOccurred,this,[retire](QProcess::ProcessError error) { if (error == QProcess::FailedToStart) retire(); });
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
    auto *process = new QProcess(this); m_process = process; trackProcess(process);
    connect(process,&QProcess::readyReadStandardOutput,this,[this,process] { if (process == m_process) readOutput(process,m_stdout,true); });
    connect(process,&QProcess::readyReadStandardError,this,[this,process] {
        if (process != m_process) return;
        m_stderr += process->readAllStandardError();
        for (qsizetype newline = m_stderr.indexOf('\n'); newline >= 0; newline = m_stderr.indexOf('\n')) {
            const auto line = m_stderr.left(newline); m_stderr.remove(0,newline + 1); handleLine(line,true);
        }
        if (m_stderr.size() > maximumLineBytes) m_stderr = m_stderr.right(maximumDiagnosticBytes);
    });
    connect(process,qOverload<int,QProcess::ExitStatus>(&QProcess::finished),this,&AnalysisService::finishAnalysis);
    connect(process,&QProcess::errorOccurred,this,[this,process](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart || process != m_process) return;
        const QString failure = QStringLiteral("Audio analysis failed to start: %1").arg(process->errorString());
        m_process = nullptr; m_status = {}; m_restart = false;
        emit statusChanged(status()); emit finished({},failure,false); emit notice(failure,10000);
    });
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
        auto process = QPointer<QProcess>(m_process);
        process->terminate();
        const bool featurePhase = m_status.phase == QStringLiteral("scalar-features") || m_status.phase == QStringLiteral("features");
        const int grace = featurePhase ? 120000 : 3000;
        QTimer::singleShot(grace, this, [process] { if (process && process->state() != QProcess::NotRunning) process->kill(); });
        canceledProcess = true;
    }
    if (m_model) {
        m_modelStatus.cancelRequested = true;
        auto process = QPointer<QProcess>(m_model);
        process->terminate();
        QTimer::singleShot(3000, this, [process] { if (process && process->state() != QProcess::NotRunning) process->kill(); });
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
void AnalysisService::readOutput(QProcess *process, QByteArray &buffer, bool analysis)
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
    static const QRegularExpression legacy(QStringLiteral("^progress\\s+(\\d+)/(\\d+)(?:\\s+elapsed=([0-9.]+)\\s+rate=([0-9.]+|-)\\s+eta=(\\d+|-))?$"));
    const auto match = legacy.match(text);
    if (match.hasMatch()) {
        m_status.progress = {{QStringLiteral("completed"),match.captured(1).toInt()},{QStringLiteral("total"),match.captured(2).toInt()}};
        if (!match.captured(4).isEmpty() && match.captured(4) != QStringLiteral("-")) m_status.progress.insert(QStringLiteral("rate"),match.captured(4).toDouble());
        if (!match.captured(5).isEmpty() && match.captured(5) != QStringLiteral("-")) m_status.progress.insert(QStringLiteral("eta_seconds"),match.captured(5).toDouble());
        emit statusChanged(status()); return;
    }
    if (text == QStringLiteral("phase grouping") || text == QStringLiteral("phase features")) {
        m_status.phase = text.mid(6); m_status.progress = {}; emit statusChanged(status()); return;
    }
    m_diagnostics += line + '\n';
    if (m_diagnostics.size() > maximumDiagnosticBytes) m_diagnostics = m_diagnostics.right(maximumDiagnosticBytes);
}
void AnalysisService::finishAnalysis(int exitCode, QProcess::ExitStatus exitStatus)
{
    auto *process = m_process;
    if (!process) return;
    readOutput(process,m_stdout,true);
    m_stderr += process->readAllStandardError();
    for (const auto &line : m_stderr.split('\n')) handleLine(line,true);
    if (!m_stdout.isEmpty()) handleLine(m_stdout,true);
    const bool canceled = m_status.cancelRequested || m_result.value(QStringLiteral("canceled")).toBool();
    QString error;
    if (!canceled && (exitStatus != QProcess::NormalExit || exitCode != 0)) {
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
    connect(process, &QProcess::readyReadStandardOutput, this, [this, process, generation, bytes, failure] {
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
    });
    connect(process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this,
            [this, process, generation, bytes, failure](int code, QProcess::ExitStatus state) {
        if (m_semantic != process || m_semanticGeneration != generation) return;
        if (m_semanticTimeout) m_semanticTimeout->stop();
        m_semanticTimeout = nullptr;
        m_semantic = nullptr;
        *bytes += process->readAllStandardOutput();
        QJsonParseError parse;
        const auto doc = QJsonDocument::fromJson(*bytes, &parse);
        const auto semantic = doc.object().value(QStringLiteral("semantic")).toObject();
        QString error = *failure;
        if (error.isEmpty() && (bytes->size() > maximumLineBytes || state != QProcess::NormalExit || code != 0
                               || parse.error != QJsonParseError::NoError || semantic.isEmpty()))
            error = QStringLiteral("Semantic provider status check failed");
        emit semanticStatusFinished(generation, error.isEmpty() ? semantic : QJsonObject{}, error);
    });
    connect(process, &QProcess::errorOccurred, this, [this, process, generation](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart || m_semantic != process || m_semanticGeneration != generation) return;
        if (m_semanticTimeout) m_semanticTimeout->stop();
        m_semanticTimeout = nullptr;
        m_semantic = nullptr;
        emit semanticStatusFinished(generation, {},
            QStringLiteral("Could not start semantic provider status: %1").arg(process->errorString()));
    });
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
    if (process) static_cast<SemanticStatusProcess *>(process.data())->cancel();
}

void AnalysisService::downloadSemanticModel(const QString &binary, const QString &components)
{
    if (m_stopping || m_model) { emit notice(QStringLiteral("Semantic model download is already running"),5000); return; }
    if (binary.isEmpty()) { emit semanticModelFinished(QStringLiteral("muzaiten was not found")); return; }
    auto *process = new QProcess(this); m_model = process; trackProcess(process);
    m_modelOutput.clear(); m_modelError.clear();
    m_modelStatus = {};
    m_modelStatus.running = true;
    m_modelStatus.phase = QStringLiteral("model-download");
    m_modelClock.start();
    connect(process,&QProcess::readyReadStandardOutput,this,[this,process] { if (m_model == process) readOutput(process,m_modelOutput,false); });
    connect(process,&QProcess::readyReadStandardError,this,[this,process] { m_modelError += process->readAllStandardError(); if (m_modelError.size() > maximumDiagnosticBytes) m_modelError = m_modelError.right(maximumDiagnosticBytes); });
    connect(process,qOverload<int,QProcess::ExitStatus>(&QProcess::finished),this,[this,process](int code,QProcess::ExitStatus state) {
        if (m_model != process) return;
        readOutput(process,m_modelOutput,false);
        if (!m_modelOutput.isEmpty()) handleLine(m_modelOutput,false);
        m_modelError += process->readAllStandardError();
        const bool canceled = m_modelStatus.cancelRequested;
        m_model = nullptr;
        m_modelStatus = {};
        QString failure;
        if (canceled) {
            failure = QStringLiteral("Semantic model download canceled");
        } else if (state != QProcess::NormalExit || code != 0) {
            failure = QString::fromUtf8(m_modelError).trimmed().left(240);
            if (failure.isEmpty()) failure = QStringLiteral("exit code %1").arg(code);
        }
        emit statusChanged(status());
        emit semanticModelFinished(failure);
    });
    connect(process,&QProcess::errorOccurred,this,[this,process](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart && m_model == process) {
            m_model = nullptr;
            m_modelStatus = {};
            emit statusChanged(status());
            emit semanticModelFinished(process->errorString());
        }
    });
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
        QTimer::singleShot(3000,process,[process] { if (process->state() != QProcess::NotRunning) process->kill(); });
    }
    maybeStopped();
}
void AnalysisService::maybeStopped() { if (m_stopping && idle()) emit stopped(); }
