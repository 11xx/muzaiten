#include "ui/StallProbe.h"
#include <QDebug>
#include <QTimer>

StallProbe::StallProbe(QObject *parent, int thresholdMs) : QObject(parent)
{
    auto *timer = new QTimer(this);
    timer->setTimerType(Qt::PreciseTimer);
    timer->setInterval(10);
    m_clock.start();
    connect(timer, &QTimer::timeout, this, [this, thresholdMs] {
        const qint64 now = m_clock.elapsed();
        const qint64 gap = now - m_previousMs;
        m_previousMs = now;
        if (gap <= thresholdMs) return;
        emit stallDetected(gap);
        qWarning() << "GUI event loop stalled for" << gap << "ms";
    });
    timer->start();
}
