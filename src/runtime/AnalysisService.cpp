#include "runtime/AnalysisService.h"
#include "features/FeatureStoreLock.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/SqliteDb.h"
#include "native/Utf8.h"

#include <algorithm>
#include <cassert>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace {
constexpr std::size_t maximumLineBytes = 1024 * 1024;
constexpr std::size_t maximumDiagnosticBytes = 64 * 1024;

bool parseIntExact(std::string_view sv, int &out)
{
    if (sv.empty()) return false;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
    return ec == std::errc{} && ptr == sv.data() + sv.size();
}

bool parseInt64Exact(std::string_view sv, std::int64_t &out)
{
    if (sv.empty()) return false;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
    return ec == std::errc{} && ptr == sv.data() + sv.size();
}

bool parseDoubleExact(std::string_view sv, double &out)
{
    if (sv.empty()) return false;
    const std::string buf(sv);
    char *end = nullptr;
    const double val = std::strtod(buf.c_str(), &end);
    if (end != buf.c_str() + buf.size()) return false;
    out = val;
    return true;
}

bool parseLegacyProgressLine(std::string_view text, int &completedOut, int &totalOut,
                             bool &hasRate, double &rateOut, bool &hasEta, double &etaOut)
{
    const auto tokens = muzaiten::native::split(text, ' ', false);
    if (tokens.size() != 2 && tokens.size() != 5) return false;
    if (tokens[0] != "progress") return false;
    const std::size_t slash = tokens[1].find('/');
    if (slash == std::string_view::npos || slash == 0 || slash + 1 >= tokens[1].size()) return false;
    if (!parseIntExact(tokens[1].substr(0, slash), completedOut)
        || !parseIntExact(tokens[1].substr(slash + 1), totalOut)
        || completedOut < 0 || totalOut < 0) return false;
    hasRate = false;
    hasEta = false;
    if (tokens.size() == 2) return true;
    if (!tokens[2].starts_with("elapsed=")
        || !tokens[3].starts_with("rate=")
        || !tokens[4].starts_with("eta=")) {
        return false;
    }
    double elapsed = 0.0;
    if (!parseDoubleExact(tokens[2].substr(8), elapsed)) return false;
    const std::string_view rateStr = tokens[3].substr(5);
    if (rateStr != "-") {
        if (!parseDoubleExact(rateStr, rateOut)) return false;
        hasRate = true;
    }
    const std::string_view etaStr = tokens[4].substr(4);
    if (etaStr != "-") {
        std::int64_t etaInt = 0;
        if (!parseInt64Exact(etaStr, etaInt)) return false;
        etaOut = static_cast<double>(etaInt);
        hasEta = true;
    }
    return true;
}

std::string tailBytes(std::string_view sv, std::size_t maxBytes)
{
    if (sv.size() <= maxBytes) return std::string(sv);
    return std::string(sv.substr(sv.size() - maxBytes));
}

void checkpointFeaturesWalIfPresent(const std::string &featuresPath)
{
    if (featuresPath.empty()) return;
    std::error_code ec;
    const std::filesystem::path walFs(featuresPath + "-wal");
    if (!std::filesystem::exists(walFs, ec) || std::filesystem::file_size(walFs, ec) == 0 || ec) return;
    const std::filesystem::path dbFs = std::filesystem::absolute(std::filesystem::path(featuresPath), ec).lexically_normal();
    if (!std::filesystem::is_regular_file(dbFs, ec)) return;
    const std::string lockFile = FeatureStoreLock::lockPath(featuresPath);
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

AnalysisService::AnalysisService(StoreFile database, StoreFile settings, std::string featuresPath)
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
    assert(idle());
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
        waiting.phase = "waiting";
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

void AnalysisService::start(const std::string &binary, int power, bool force)
{
    if (m_stopping) return;
    if (running()) { notice("Audio analysis is already running", 5000); return; }
    m_binary = binary; m_power = std::clamp(power, 0, 2); m_force = force;
    if (binary.empty()) { notice("muzaiten was not found next to the app or on PATH", 8000); return; }
    if (m_indexes) {
        m_waiting = true;
        statusChanged(status());
        notice("Starting audio analysis...", 0);
        return;
    }
    m_stdout.clear(); m_stderr.clear(); m_diagnostics.clear(); m_result = muzaiten::native::Json::object(); m_status = {};
    static const char *const powers[] = {"background", "balanced", "turbo"};
    m_status.running = true; m_status.phase = "files"; m_status.power = powers[m_power];
    m_clock.start();
    auto *process = trackProcess(std::make_unique<SemanticStatusProcess>());
    process->setCreateNewSession(false);
    m_process = process;
    process->onReadyReadStdout = [this, process] { if (process == m_process) readOutput(process, m_stdout, true); };
    process->onReadyReadStderr = [this, process] {
        if (process != m_process) return;
        m_stderr += process->readAllStandardError();
        for (std::size_t newline = m_stderr.find('\n'); newline != std::string::npos; newline = m_stderr.find('\n')) {
            const std::string line = m_stderr.substr(0, newline);
            m_stderr.erase(0, newline + 1);
            handleLine(line, true);
        }
        if (m_stderr.size() > maximumLineBytes) m_stderr = tailBytes(m_stderr, maximumDiagnosticBytes);
    };
    process->onFinished = [this, process](int exitCode, SemanticStatusProcess::ExitStatus exitStatus) {
        if (process == m_process) finishAnalysis(exitCode, exitStatus);
        retireProcess(process);
    };
    process->onFailedToStart = [this, process](const std::string &err) {
        if (process == m_process) {
            const std::string failure = "Audio analysis failed to start: " + err;
            m_process = nullptr; m_status = {}; m_restart = false;
            statusChanged(status()); finished(muzaiten::native::Json::object(), failure, false); notice(failure, 10000);
        }
        retireProcess(process);
    };
    process->setProgram(binary);
    std::vector<std::string> arguments{"features", "refresh", "--library", m_database.path(), "--state", m_settings.path(),
                                       "--features", m_featuresPath, "--power", m_status.power, "--progress=jsonl"};
    if (m_force) arguments.push_back("--force");
    process->setArguments(std::move(arguments));
    statusChanged(status());
    notice("Starting audio analysis...", 0);
    process->start();
}

void AnalysisService::cancel()
{
    const bool wasWaiting = std::exchange(m_waiting, false);
    bool canceledProcess = false;
    if (m_process) {
        m_status.cancelRequested = true;
        m_process->terminate();
        const bool featurePhase = m_status.phase == "scalar-features" || m_status.phase == "features";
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
        notice(canceledProcess ? "Canceling analysis..." : "Audio analysis canceled", 4000);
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
    if (!value && std::exchange(m_waiting, false) && !m_stopping) start(m_binary, m_power, m_force);
}

void AnalysisService::readOutput(SemanticStatusProcess *process, std::string &buffer, bool analysis)
{
    buffer += process->readAllStandardOutput();
    for (std::size_t newline = buffer.find('\n'); newline != std::string::npos; newline = buffer.find('\n')) {
        const std::string line = buffer.substr(0, newline);
        buffer.erase(0, newline + 1);
        handleLine(line, analysis);
    }
    if (buffer.size() > maximumLineBytes) { buffer.clear(); process->kill(); notice("Analysis returned an oversized progress record", 10000); }
}

void AnalysisService::handleLine(std::string_view line, bool analysis)
{
    if (muzaiten::native::trim(line).empty()) return;
    if (const auto parsed = muzaiten::native::parseJsonObject(line); parsed.has_value()) {
        const auto &event = *parsed;
        if (!analysis) {
            if (m_model != nullptr) {
                const std::string phase = muzaiten::native::toLowerAscii(
                    muzaiten::native::trim(muzaiten::native::getString(event, "phase")));
                if (phase == "model-convert" || phase == "convert") {
                    m_modelStatus.phase = "model-convert";
                } else if (phase == "model-download" || phase == "download") {
                    m_modelStatus.phase = "model-download";
                } else if (!phase.empty()) {
                    m_modelStatus.phase = phase;
                }
                m_modelStatus.progress = event;
                statusChanged(status());
            }
            semanticModelProgress(event);
            return;
        }
        const auto kind = muzaiten::native::getString(event, "event");
        if (kind == "result") { m_result = muzaiten::native::getObjectOrEmpty(event, "result"); return; }
        if (kind == "progress" || kind == "phase") {
            m_status.phase = muzaiten::native::getString(event, "phase", m_status.phase);
            m_status.progress = event;
            statusChanged(status()); return;
        }
    }
    if (!analysis) return;
    const std::string text = muzaiten::native::trimUnicode(line);
    int completed = 0, total = 0;
    bool hasRate = false, hasEta = false;
    double rate = 0.0, eta = 0.0;
    if (parseLegacyProgressLine(text, completed, total, hasRate, rate, hasEta, eta)) {
        m_status.progress = muzaiten::native::Json{{"completed", completed}, {"total", total}};
        if (hasRate) m_status.progress["rate"] = rate;
        if (hasEta) m_status.progress["eta_seconds"] = eta;
        statusChanged(status()); return;
    }
    if (text == "phase grouping" || text == "phase features") {
        m_status.phase = text.substr(6); m_status.progress = muzaiten::native::Json::object(); statusChanged(status()); return;
    }
    m_diagnostics.append(line);
    m_diagnostics.push_back('\n');
    if (m_diagnostics.size() > maximumDiagnosticBytes) m_diagnostics = tailBytes(m_diagnostics, maximumDiagnosticBytes);
}

void AnalysisService::finishAnalysis(int exitCode, SemanticStatusProcess::ExitStatus exitStatus)
{
    auto *process = m_process;
    if (!process) return;
    readOutput(process, m_stdout, true);
    m_stderr += process->readAllStandardError();
    for (const auto line : muzaiten::native::split(m_stderr, '\n', true)) handleLine(line, true);
    if (!m_stdout.empty()) handleLine(m_stdout, true);
    const bool canceled = m_status.cancelRequested || muzaiten::native::getBool(m_result, "canceled", false);
    std::string error;
    if (!canceled && (exitStatus != SemanticStatusProcess::NormalExit || exitCode != 0)) {
        error = tailBytes(muzaiten::native::trimUnicode(m_diagnostics), 240);
        if (error.empty()) error = "exit code " + std::to_string(exitCode);
    } else if (!canceled && m_result.empty()) error = "Audio analysis finished but returned invalid JSON";
    const bool restart = std::exchange(m_restart, false) && !m_stopping;
    if (!m_stopping && !restart && !canceled && error.empty())
        checkpointFeaturesWalIfPresent(m_featuresPath);
    m_process = nullptr; m_status = {};
    statusChanged(status()); finished(m_result, error, canceled);
    if (restart) start(m_binary, m_power, m_force);
}

bool AnalysisService::requestSemanticStatus(const std::string &binary, std::uint64_t generation)
{
    if (m_stopping || generation <= m_semanticGeneration) return false;
    cancelSemanticStatus();
    m_semanticGeneration = generation;
    if (binary.empty()) {
        semanticStatusFinished(generation, muzaiten::native::Json::object(), "muzaiten was not found");
        return true;
    }
    auto *process = trackProcess(std::make_unique<SemanticStatusProcess>());
    m_semantic = process;
    auto bytes = std::make_shared<std::string>();
    auto failure = std::make_shared<std::string>();
    process->onReadyReadStdout = [this, process, generation, bytes, failure] {
        if (m_semantic != process || m_semanticGeneration != generation) {
            process->readAllStandardOutput();
            return;
        }
        *bytes += process->readAllStandardOutput();
        if (bytes->size() > maximumLineBytes) {
            bytes->clear();
            *failure = "Semantic provider status response is too large";
            process->cancel();
        }
    };
    process->onFinished = [this, process, generation, bytes, failure](int code, SemanticStatusProcess::ExitStatus state) {
        if (m_semantic == process && m_semanticGeneration == generation) {
            m_semanticTimeout.stop();
            m_semantic = nullptr;
            *bytes += process->readAllStandardOutput();
            const auto parsed = muzaiten::native::parseJsonObject(*bytes);
            const auto semantic = parsed ? muzaiten::native::getObjectOrEmpty(*parsed, "semantic")
                                         : muzaiten::native::Json::object();
            std::string error = *failure;
            if (error.empty() && (bytes->size() > maximumLineBytes || state != SemanticStatusProcess::NormalExit || code != 0
                                   || !parsed.has_value() || semantic.empty()))
                error = "Semantic provider status check failed";
            semanticStatusFinished(generation, error.empty() ? semantic : muzaiten::native::Json::object(), error);
        }
        retireProcess(process);
    };
    process->onFailedToStart = [this, process, generation](const std::string &err) {
        if (m_semantic == process && m_semanticGeneration == generation) {
            m_semanticTimeout.stop();
            m_semantic = nullptr;
            semanticStatusFinished(generation, muzaiten::native::Json::object(),
                "Could not start semantic provider status: " + err);
        }
        retireProcess(process);
    };
    const auto alive = m_alive.token();
    m_semanticTimeout.onTimeout([this, alive, process, generation] {
        if (!alive.alive() || m_semantic != process || m_semanticGeneration != generation) return;
        cancelSemanticStatus(generation);
        semanticStatusFinished(generation, muzaiten::native::Json::object(),
            "Semantic provider status check timed out after 45 seconds");
    });
    process->setProgram(binary);
    process->setArguments({"features", "status", "--semantic-only", "--state", m_settings.path(), "--json"});
    m_semanticTimeout.start(45'000);
    process->start();
    return true;
}

bool AnalysisService::semanticStatusRunning(std::uint64_t generation) const
{
    return m_semantic != nullptr && (generation == 0 || generation == m_semanticGeneration);
}

void AnalysisService::cancelSemanticStatus(std::uint64_t generation)
{
    if (generation != 0 && generation != m_semanticGeneration) return;
    m_semanticTimeout.stop();
    auto *process = m_semantic;
    m_semantic = nullptr;
    if (process) process->cancel();
}

void AnalysisService::downloadSemanticModel(const std::string &binary, const std::string &components)
{
    if (m_stopping || m_model) { notice("Semantic model download is already running", 5000); return; }
    if (binary.empty()) { semanticModelFinished("muzaiten was not found"); return; }
    auto *process = trackProcess(std::make_unique<SemanticStatusProcess>());
    process->setCreateNewSession(false);
    m_model = process;
    m_modelOutput.clear(); m_modelError.clear();
    m_modelStatus = {};
    m_modelStatus.running = true;
    m_modelStatus.phase = "model-download";
    m_modelClock.start();
    process->onReadyReadStdout = [this, process] { if (m_model == process) readOutput(process, m_modelOutput, false); };
    process->onReadyReadStderr = [this, process] {
        m_modelError += process->readAllStandardError();
        if (m_modelError.size() > maximumDiagnosticBytes) m_modelError = tailBytes(m_modelError, maximumDiagnosticBytes);
    };
    process->onFinished = [this, process](int code, SemanticStatusProcess::ExitStatus state) {
        if (m_model == process) {
            readOutput(process, m_modelOutput, false);
            if (!m_modelOutput.empty()) handleLine(m_modelOutput, false);
            m_modelError += process->readAllStandardError();
            const bool canceled = m_modelStatus.cancelRequested;
            m_model = nullptr;
            m_modelStatus = {};
            std::string failure;
            if (canceled) {
                failure = "Semantic model download canceled";
            } else if (state != SemanticStatusProcess::NormalExit || code != 0) {
                const std::string trimmed = muzaiten::native::trimUnicode(m_modelError);
                failure = trimmed.size() <= 240 ? trimmed : trimmed.substr(0, 240);
                if (failure.empty()) failure = "exit code " + std::to_string(code);
            }
            statusChanged(status());
            semanticModelFinished(failure);
        }
        retireProcess(process);
    };
    process->onFailedToStart = [this, process](const std::string &err) {
        if (m_model == process) {
            m_model = nullptr;
            m_modelStatus = {};
            statusChanged(status());
            semanticModelFinished(err);
        }
        retireProcess(process);
    };
    process->setProgram(binary);
    process->setArguments({"features", "model", "download", "--state", m_settings.path(),
                           "--features", m_featuresPath, "--components", components, "--progress=jsonl"});
    statusChanged(status());
    notice("Starting semantic model download...", 0);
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
