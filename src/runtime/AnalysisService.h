#pragma once

#include "app/StoreFile.h"
#include "runtime/SemanticStatusProcess.h"

#include "native/Deadline.h"
#include "native/EventLoop.h"
#include "native/Signal.h"
#include <QJsonObject>

#include <memory>
#include <unordered_map>

struct AnalysisStatus {
    bool running = false;
    bool cancelRequested = false;
    QString phase;
    QString power;
    QJsonObject progress;
    double elapsedSecs = 0;
};

class AnalysisService final {
public:
    AnalysisService(StoreFile database, StoreFile settings, QString featuresPath);
    ~AnalysisService();

    AnalysisService(const AnalysisService &) = delete;
    AnalysisService &operator=(const AnalysisService &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    bool running() const;
    bool modelRunning() const;
    bool idle() const;
    AnalysisStatus status() const;
    void start(const QString &binary, int power = 0);
    void cancel();
    void restartWithPower(int power);
    void setIndexMaintenanceRunning(bool running);
    quint64 nextSemanticStatusGeneration() const { return m_semanticGeneration + 1; }
    bool requestSemanticStatus(const QString &binary, quint64 generation);
    bool semanticStatusRunning(quint64 generation = 0) const;
    void cancelSemanticStatus(quint64 generation = 0);
    void downloadSemanticModel(const QString &binary, const QString &components);
    void shutdown();

    muzaiten::native::Signal<AnalysisStatus> statusChanged;
    muzaiten::native::Signal<QJsonObject, QString, bool> finished;
    muzaiten::native::Signal<quint64, QJsonObject, QString> semanticStatusFinished;
    muzaiten::native::Signal<QJsonObject> semanticModelProgress;
    muzaiten::native::Signal<QString> semanticModelFinished;
    muzaiten::native::Signal<QString, int> notice;
    muzaiten::native::Signal<> stopped;

private:
    void readOutput(SemanticStatusProcess *process, QByteArray &buffer, bool analysis);
    void handleLine(const QByteArray &line, bool analysis);
    void finishAnalysis(int exitCode, SemanticStatusProcess::ExitStatus status);
    void maybeStopped();
    SemanticStatusProcess *trackProcess(std::unique_ptr<SemanticStatusProcess> process);
    void retireProcess(SemanticStatusProcess *process);
    void scheduleKill(SemanticStatusProcess *process, int graceMs);

    muzaiten::native::EventLoop *m_loop = nullptr;
    StoreFile m_database;
    StoreFile m_settings;
    QString m_featuresPath;
    QString m_binary;
    int m_power = 0;
    SemanticStatusProcess *m_process = nullptr;
    SemanticStatusProcess *m_model = nullptr;
    SemanticStatusProcess *m_semantic = nullptr;
    muzaiten::native::NativeTimer m_semanticTimeout;
    quint64 m_semanticGeneration = 0;
    QByteArray m_stdout;
    QByteArray m_stderr;
    QByteArray m_diagnostics;
    std::unordered_map<SemanticStatusProcess *, std::unique_ptr<SemanticStatusProcess>> m_processes;
    QByteArray m_modelOutput;
    QByteArray m_modelError;
    QJsonObject m_result;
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
