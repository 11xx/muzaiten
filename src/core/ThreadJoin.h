#pragma once

#include <QThread>
#include <QTimer>

namespace ThreadJoin {
inline void deleteWhenJoined(QThread *thread)
{
    if (thread->wait(0)) thread->deleteLater();
    else QTimer::singleShot(10, thread, [thread] { deleteWhenJoined(thread); });
}
}
