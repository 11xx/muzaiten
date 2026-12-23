#include "runtime/AnalysisService.h"
#include "runtime/JsonQt.h"
#include "features/FeatureStoreLock.h"
#include "native/Fs.h"
#include "native/SqliteDb.h"
#include <algorithm>
#include <chrono>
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
    const std::string lockFile = FeatureStoreLock::lockPath(featuresPath.toStdString());
    if (lockFile.empty()) return;
    muzaiten::native::LockFile lock{std::filesystem::path(lockFile)};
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
} // namespace

AnalysisService::AnalysisService(StoreFile database, StoreFile settings, QString featuresPath)
    : m_loop(&muzaiten::native::EventLoop::requireCurrent())
    , m_database(std::move(database))
    , m_settings(std::move(settings))
    , m_featuresPath(std::move(featuresPath))
    , m_semanticTimeout(*m_loop)
{
    m_semanticTimeout.setSingleShot(true);
}

AnalysisService::~AnalysisService()
{
    m_alive.invalidate();
    m_semanticTimeout.stop();
    Q_ASSERT(idle());
}

bool AnalysisService::running() const { return m_process != nullptr || m_model != nullptr || m_waiting; }
bool AnalysisService::modelRunning() const { return m_model != nullptr; }
bool AnalysisService::idle() const { return m_processes.empty() && !m_waiting; }

AnalysisStatus AnalysisService::status() const
{
    if (m_process != nullptr) {
        auto value = m_status;
        if (value.running && m_clock.isValid()) value.elapsedSecs = static_cast<double>(m_clock.elapsedMs()) / 1000.0;
        return value;
    }
    if (m_model != nullptr) {
        auto value = m_modelStatus;
        if (value.running && m_modelClock.isValid()) value.elapsedSecs = static_cast<double>(m_modelClock.elapsedMs()) / 1000.0;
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

SemanticStatusProcess *AnalysisService::trackProcess(std::unique_ptr<SemanticStatusProcess> process)
{
    auto *raw = process.get();
    m_processes.emplace(raw, std::move(process));
    return raw;
}

void AnalysisService::retireProcess(SemanticStatusProcess *process)
{
    const auto alive = m_alive.token();
    muzaiten::native::postGuarded(*m_loop, alive, [this, process] {
        if (m_processes.erase(process) == 0) return;
        maybeStopped();
    });
}

void AnalysisService::scheduleKill(SemanticStatusProcess *process, int graceMs)
{
    if (!process) return;
    const auto alive = m_alive.token();
    const auto procAlive = process->aliveToken();
    m_loop->scheduleAfter(std::chrono::milliseconds(graceMs), [alive, procAlive, process]() {
        if (alive.alive() && procAlive.alive() && process->state() != SemanticStatusProcess::NotRunning) {
            process->kill();
        }
    });
}

void AnalysisService::start(const QString &binary, int power)
{
    if (m_stopping) return;
    if (running()) { notice(QStringLiteral("Audio analysis is already running"), 5000); return; }
    m_binary = binary; m_power = std::clamp(power, 0, 2);
    if (binary.isEmpty()) { notice(QStringLiteral("muzaiten was not found next to the app or on PATH"), 8000); return; }
    if (m_indexes) {
        m_waiting = true;
        statusChanged(status());
        notice(QStringLiteral("Starting audio analysis..."), 0);
        return;
    }
    m_stdout.clear(); m_stderr.clear(); m_diagnostics.clear(); m_result = muzaiten::native::Json::object(); m_status = {};
    static const char *const powers[] = {"background", "balanced", "turbo"};
    m_status.running = true; m_status.phase = QStringLiteral("files"); m_status.power = QString::fromLatin1(powers[m_power]);
    m_clock.start();
    auto *process = trackProcess(std::make_unique<SemanticStatusProcess>());
    process->setCreateNewSession(false);
    m_process = process;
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
            statusChanged(status()); finished(muzaiten::native::Json::object(), failure, false); notice(failure, 10000);
        }
        retireProcess(process);
    };
    process->setProgram(binary);
    process->setArguments({QStringLiteral("features"), QStringLiteral("refresh"), QStringLiteral("--library"), QString::fromStdString(m_database.path()), QStringLiteral("--state"), QString::fromStdString(m_settings.path()), QStringLiteral("--features"), m_featuresPath,
                           QStringLiteral("--power"), m_status.power, QStringLiteral("--progress=jsonl")});
    statusChanged(status());
    notice(QStringLiteral("Starting audio analysis..."), 0);
    process->start();
}

void AnalysisService::cancel()
{
    const bool wasWaiting = std::exchange(m_waiting, false);
    bool canceledProcess = false;
    if (m_process) {
        m_status.cancelRequested = true;
        m_process->terminate();
        const bool featurePhase = m_status.phase == QStringLiteral("scalar-features") || m_status.phase == QStringLiteral("features");
        const int grace = featurePhase ? 120000 : 3000;
        scheduleKill(m_process, grace);
        canceledProcess = true;
    }
    if (m_model) {
        m_modelStatus.cancelRequested = true;
        m_model->terminate();
        scheduleKill(m_model, 3000);
        canceledProcess = true;
    }
    if (wasWaiting || canceledProcess) {
        statusChanged(status());
        notice(canceledProcess ? QStringLiteral("Canceling analysis...")
                               : QStringLiteral("Audio analysis canceled"), 4000);
    }
}

void AnalysisService::restartWithPower(int power)
{
    m_power = std::clamp(power, 0, 2);
    if (m_process) { m_restart = true; cancel(); }
}

void AnalysisService::setIndexMaintenanceRunning(bool value)
{
    m_indexes = value;
    if (!value && std::exchange(m_waiting, false) && !m_stopping) start(m_binary, m_power);
}

void AnalysisService::readOutput(SemanticStatusProcess *process, QByteArray &buffer, bool analysis)
{
    buffer += process->readAllStandardOutput();
    for (qsizetype newline = buffer.indexOf('\n'); newline >= 0; newline = buffer.indexOf('\n')) {
        const auto line = buffer.left(newline); buffer.remove(0, newline + 1); handleLine(line, analysis);
    }
    if (buffer.size() > maximumLineBytes) { buffer.clear(); process->kill(); notice(QStringLiteral("Analysis returned an oversized progress record"), 10000); }
}

void AnalysisService::handleLine(const QByteArray &line, bool analysis)
{
    if (line.trimmed().isEmpty()) return;
    if (const auto parsed = muzaiten::jsonqt::parseJsonObject(line); parsed.has_value()) {
        const auto &event = *parsed;
        if (!analysis) {
            if (m_model != nullptr) {
                const QString phase = muzaiten::jsonqt::qstr(event, "phase").trimmed().toLower();
                if (phase == QLatin1String("model-convert") || phase == QLatin1String("convert")) {
                    m_modelStatus.phase = QStringLiteral("model-convert");
                } else if (phase == QLatin1String("model-download") || phase == QLatin1String("download")) {
                    m_modelStatus.phase = QStringLiteral("model-download");
                } else if (!phase.isEmpty()) {
                    m_modelStatus.phase = phase;
                }
                m_modelStatus.progress = event;
                statusChanged(status());
            }
            semanticModelProgress(event);
            return;
        }
        const auto kind = muzaiten::jsonqt::qstr(event, "event");
        if (kind == QStringLiteral("result")) { m_result = muzaiten::jsonqt::fieldObject(event, "result"); return; }
        if (kind == QStringLiteral("progress") || kind == QStringLiteral("phase")) {
            m_status.phase = muzaiten::jsonqt::qstr(event, "phase", m_status.phase);
            m_status.progress = event;
            statusChanged(status()); return;
        }
    }
    if (!analysis) return;
    const QString text = QString::fromUtf8(line).trimmed();
    int completed = 0, total = 0;
    bool hasRate = false, hasEta = false;
    double rate = 0.0, eta = 0.0;
    if (parseLegacyProgressLine(text, completed, total, hasRate, rate, hasEta, eta)) {
        m_status.progress = muzaiten::native::Json{{"completed", completed}, {"total", total}};
        if (hasRate) m_status.progress["rate"] = rate;
        if (hasEta) m_status.progress["eta_seconds"] = eta;
        statusChanged(status()); return;
    }
    if (text == QStringLiteral("phase grouping") || text == QStringLiteral("phase features")) {
        m_status.phase = text.mid(6); m_status.progress = muzaiten::native::Json::object(); statusChanged(status()); return;
    }
    m_diagnostics += line + '\n';
    if (m_diagnostics.size() > maximumDiagnosticBytes) m_diagnostics = m_diagnostics.right(maximumDiagnosticBytes);
}

void AnalysisService::finishAnalysis(int exitCode, SemanticStatusProcess::ExitStatus exitStatus)
{
    auto *process = m_process;
    if (!process) return;
    readOutput(process, m_stdout, true);
    m_stderr += process->readAllStandardError();
    for (const auto &line : m_stderr.split('\n')) handleLine(line, true);
    if (!m_stdout.isEmpty()) handleLine(m_stdout, true);
    const bool canceled = m_status.cancelRequested || muzaiten::jsonqt::boolField(m_result, "canceled", false);
    QString error;
    if (!canceled && (exitStatus != SemanticStatusProcess::NormalExit || exitCode != 0)) {
        error = QString::fromUtf8(m_diagnostics).trimmed().right(240);
        if (error.isEmpty()) error = QStringLiteral("exit code %1").arg(exitCode);
    } else if (!canceled && m_result.empty()) error = QStringLiteral("Audio analysis finished but returned invalid JSON");
    const bool restart = std::exchange(m_restart, false) && !m_stopping;
    if (!m_stopping && !restart && !canceled && error.isEmpty())
        checkpointFeaturesWalIfPresent(m_featuresPath);
    m_process = nullptr; m_status = {};
    statusChanged(status()); finished(m_result, error, canceled);
    if (restart) start(m_binary, m_power);
}

bool AnalysisService::requestSemanticStatus(const QString &binary, quint64 generation)
{
    if (m_stopping || generation <= m_semanticGeneration) return false;
    cancelSemanticStatus();
    m_semanticGeneration = generation;
    if (binary.isEmpty()) {
        semanticStatusFinished(generation, muzaiten::native::Json::object(), QStringLiteral("muzaiten was not found"));
        return true;
    }
    auto *process = trackProcess(std::make_unique<SemanticStatusProcess>());
    m_semantic = process;
    auto bytes = std::make_shared<QByteArray>();
    auto failure = std::make_shared<QString>();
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
            m_semanticTimeout.stop();
            m_semantic = nullptr;
            *bytes += process->readAllStandardOutput();
            const auto parsed = muzaiten::jsonqt::parseJsonObject(*bytes);
            const auto semantic = parsed ? muzaiten::jsonqt::fieldObject(*parsed, "semantic")
                                         : muzaiten::native::Json::object();
            QString error = *failure;
            if (error.isEmpty() && (bytes->size() > maximumLineBytes || state != SemanticStatusProcess::NormalExit || code != 0
                                   || !parsed.has_value() || semantic.empty()))
                error = QStringLiteral("Semantic provider status check failed");
            semanticStatusFinished(generation, error.isEmpty() ? semantic : muzaiten::native::Json::object(), error);
        }
        retireProcess(process);
    };
    process->onFailedToStart = [this, process, generation](const QString &err) {
        if (m_semantic == process && m_semanticGeneration == generation) {
            m_semanticTimeout.stop();
            m_semantic = nullptr;
            semanticStatusFinished(generation, muzaiten::native::Json::object(),
                QStringLiteral("Could not start semantic provider status: %1").arg(err));
        }
        retireProcess(process);
    };
    const auto alive = m_alive.token();
    m_semanticTimeout.onTimeout([this, alive, process, generation] {
        if (!alive.alive() || m_semantic != process || m_semanticGeneration != generation) return;
        cancelSemanticStatus(generation);
        semanticStatusFinished(generation, muzaiten::native::Json::object(),
            QStringLiteral("Semantic provider status check timed out after 45 seconds"));
    });
    process->setProgram(binary);
    process->setArguments({QStringLiteral("features"), QStringLiteral("status"), QStringLiteral("--semantic-only"), QStringLiteral("--state"), QString::fromStdString(m_settings.path()), QStringLiteral("--json")});
    m_semanticTimeout.start(45'000);
    process->start();
    return true;
}

bool AnalysisService::semanticStatusRunning(quint64 generation) const
{
    return m_semantic != nullptr && (generation == 0 || generation == m_semanticGeneration);
}

void AnalysisService::cancelSemanticStatus(quint64 generation)
{
    if (generation != 0 && generation != m_semanticGeneration) return;
    m_semanticTimeout.stop();
    auto *process = m_semantic;
    m_semantic = nullptr;
    if (process) process->cancel();
}

void AnalysisService::downloadSemanticModel(const QString &binary, const QString &components)
{
    if (m_stopping || m_model) { notice(QStringLiteral("Semantic model download is already running"), 5000); return; }
    if (binary.isEmpty()) { semanticModelFinished(QStringLiteral("muzaiten was not found")); return; }
    auto *process = trackProcess(std::make_unique<SemanticStatusProcess>());
    process->setCreateNewSession(false);
    m_model = process;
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
            statusChanged(status());
            semanticModelFinished(failure);
        }
        retireProcess(process);
    };
    process->onFailedToStart = [this, process](const QString &err) {
        if (m_model == process) {
            m_model = nullptr;
            m_modelStatus = {};
            statusChanged(status());
            semanticModelFinished(err);
        }
        retireProcess(process);
    };
    process->setProgram(binary);
    process->setArguments({QStringLiteral("features"), QStringLiteral("model"), QStringLiteral("download"), QStringLiteral("--state"), QString::fromStdString(m_settings.path()),
                           QStringLiteral("--features"), m_featuresPath, QStringLiteral("--components"), components, QStringLiteral("--progress=jsonl")});
    statusChanged(status());
    notice(QStringLiteral("Starting semantic model download..."), 0);
    semanticModelProgress(muzaiten::native::Json::object());
    process->start();
}

void AnalysisService::shutdown()
{
    if (m_stopping) return;
    m_stopping = true; m_restart = false; m_waiting = false; cancel(); cancelSemanticStatus();
    for (const auto &[process, owned] : m_processes) {
        process->terminate();
        scheduleKill(process, 3000);
    }
    maybeStopped();
}

void AnalysisService::maybeStopped() { if (m_stopping && idle()) stopped(); }
