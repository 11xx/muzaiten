#pragma once

#include <QFutureWatcher>
#include <QObject>
#include <QtConcurrentRun>
#include <functional>
#include <type_traits>
#include <utility>

// Work owns its input values. Completion runs only while context is alive;
// callers fence changing model and query revisions before installing results.
namespace AsyncUiWork {
template <typename Work, typename Done>
void run(QObject *context, Work work, Done done)
{
    using Value = std::invoke_result_t<Work>;
    auto *watcher = new QFutureWatcher<Value>(context);
    QObject::connect(watcher, &QFutureWatcher<Value>::finished, context,
        [watcher, done = std::move(done)]() mutable {
            Value result = watcher->result();
            watcher->deleteLater();
            std::invoke(done, std::move(result));
        });
    watcher->setFuture(QtConcurrent::run(std::move(work)));
}
}
