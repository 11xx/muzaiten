#pragma once

#include "app/StoreFile.h"
#include "runtime/SemanticStatusProcess.h"

#include "native/Deadline.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Signal.h"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>

struct AnalysisStatus {
    bool running = false;
    bool cancelRequested = false;
    std::string phase;
    std::string power;
    muzaiten::native::Json progress = muzaiten::native::Json::object();
    double elapsedSecs = 0;
};

class AnalysisService final {
public:
    AnalysisService(StoreFile database, StoreFile settings, std::string featuresPath);
    ~AnalysisService();

    AnalysisService(const AnalysisService &) = delete;
    AnalysisService &operator=(const AnalysisService &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    bool running() const;
    bool modelRunning() const;
    bool idle() const;
    AnalysisStatus status() const;
    // force measures every song again instead of only new and changed ones.
    void start(const std::string &binary, int power = 0, bool force = false);
    void cancel();
    void restartWithPower(int power);
    void setIndexMaintenanceRunning(bool running);
    std::uint64_t nextSemanticStatusGeneration() const { return m_semanticGeneration + 1; }
    bool requestSemanticStatus(const std::string &binary, std::uint64_t generation);
    bool semanticStatusRunning(std::uint64_t generation = 0) const;
    void cancelSemanticStatus(std::uint64_t generation = 0);
    void downloadSemanticModel(const std::string &binary, const std::string &components);
    void shutdown();

    muzaiten::native::Signal<AnalysisStatus> statusChanged;
    muzaiten::native::Signal<muzaiten::native::Json, std::string, bool> finished;
    muzaiten::native::Signal<std::uint64_t, muzaiten::native::Json, std::string> semanticStatusFinished;
    muzaiten::native::Signal<muzaiten::native::Json> semanticModelProgress;
    muzaiten::native::Signal<std::string> semanticModelFinished;
    muzaiten::native::Signal<std::string, int> notice;
    muzaiten::native::Signal<> stopped;

private:
    void readOutput(SemanticStatusProcess *process, std::string &buffer, bool analysis);
    void handleLine(std::string_view line, bool analysis);
    void finishAnalysis(int exitCode, SemanticStatusProcess::ExitStatus status);
    void maybeStopped();
    SemanticStatusProcess *trackProcess(std::unique_ptr<SemanticStatusProcess> process);
    void retireProcess(SemanticStatusProcess *process);
    void scheduleKill(SemanticStatusProcess *process, int graceMs);

    muzaiten::native::EventLoop *m_loop = nullptr;
    StoreFile m_database;
    StoreFile m_settings;
    std::string m_featuresPath;
    std::string m_binary;
    int m_power = 0;
    bool m_force = false;
    SemanticStatusProcess *m_process = nullptr;
    SemanticStatusProcess *m_model = nullptr;
    SemanticStatusProcess *m_semantic = nullptr;
    muzaiten::native::NativeTimer m_semanticTimeout;
    std::uint64_t m_semanticGeneration = 0;
    std::string m_stdout;
    std::string m_stderr;
    std::string m_diagnostics;
    std::unordered_map<SemanticStatusProcess *, std::unique_ptr<SemanticStatusProcess>> m_processes;
    std::string m_modelOutput;
    std::string m_modelError;
    muzaiten::native::Json m_result = muzaiten::native::Json::object();
    AnalysisStatus m_status;
    AnalysisStatus m_modelStatus;
    muzaiten::native::ElapsedTimer m_clock;
    muzaiten::native::ElapsedTimer m_modelClock;
    bool m_indexes = false;
    bool m_waiting = false;
    bool m_restart = false;
    bool m_stopping = false;
    muzaiten::native::AliveGuard m_alive;
};
