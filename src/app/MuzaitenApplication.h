#pragma once

#include <QApplication>

class MuzaitenApplication : public QApplication {
    Q_OBJECT

public:
    MuzaitenApplication(int &argc, char **argv);

    int run();

private:
    struct RuntimeProbeResult {
        bool reachable = false;
        bool ok = false;
        bool headless = false;
        bool startupComplete = false;
        bool generationMismatch = false;
        QString generation;
        QString runtimeSocket;
        qint64 pid = 0;
    };

    static RuntimeProbeResult probeRunningRuntime(const QString &socketPath,
                                                  const QString &expectedGeneration,
                                                  bool enforceGeneration);
    static bool hasRunningHeadlessRuntime(const QString &stateDir, const QString &generationId,
                                          RuntimeProbeResult *outProbe = nullptr);
    bool raiseRunningInstance(const QString &stateDir, const QString &generationId);
    void configureCommandLine();
    void configureLogging(bool verbose);
};
