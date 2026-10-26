#pragma once

#include <QElapsedTimer>
#include <QObject>

class QTimer;

// Measures GUI event-loop scheduling gaps without inspecting worker threads.
class StallProbe final : public QObject {
    Q_OBJECT
public:
    explicit StallProbe(QObject *parent = nullptr, int thresholdMs = 50);
signals:
    void stallDetected(qint64 gapMs);
private:
    QElapsedTimer m_clock;
    qint64 m_previousMs = 0;
};
