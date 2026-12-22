#pragma once

#include "app/StoreFile.h"
#include "runtime/SemanticStatusProcess.h"

#include "native/Deadline.h"
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QSet>

struct AnalysisStatus {
    bool running = false;
    bool cancelRequested = false;
    QString phase;
    QString power;
    QJsonObject progress;
    double elapsedSecs = 0;
};
Q_DECLARE_METATYPE(AnalysisStatus)

class QTimer;

class AnalysisService final : public QObject {
    Q_OBJECT
public:
    AnalysisService(StoreFile database, StoreFile settings, QString featuresPath, QObject *parent = nullptr);
    ~AnalysisService() override;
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
signals:
    void statusChanged(AnalysisStatus status);
    void finished(QJsonObject result, QString error, bool canceled);
    void semanticStatusFinished(quint64 generation, QJsonObject semantic, QString error);
    void semanticModelProgress(QJsonObject progress);
    void semanticModelFinished(QString error);
    void notice(QString message, int timeoutMs);
    void stopped();
private:
    void readOutput(SemanticStatusProcess *process, QByteArray &buffer, bool analysis);
    void handleLine(const QByteArray &line, bool analysis);
    void finishAnalysis(int exitCode, SemanticStatusProcess::ExitStatus status);
    void maybeStopped();
    void trackProcess(SemanticStatusProcess *process);
    void retireProcess(SemanticStatusProcess *process);
    StoreFile m_database;
    StoreFile m_settings;
    QString m_featuresPath;
    QString m_binary;
    int m_power = 0;
    SemanticStatusProcess *m_process = nullptr;
    SemanticStatusProcess *m_model = nullptr;
    QPointer<SemanticStatusProcess> m_semantic;
    QPointer<QTimer> m_semanticTimeout;
    quint64 m_semanticGeneration = 0;
    QByteArray m_stdout;
    QByteArray m_stderr;
    QByteArray m_diagnostics;
    QSet<SemanticStatusProcess *> m_processes;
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
};
