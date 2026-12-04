#pragma once

#include <QApplication>

class MuzaitenApplication : public QApplication {
    Q_OBJECT

public:
    MuzaitenApplication(int &argc, char **argv);

    int run();

private:
    bool raiseRunningInstance(const QString &stateDir, const QString &generationId);
    void configureCommandLine();
    void configureLogging(bool verbose);
};
