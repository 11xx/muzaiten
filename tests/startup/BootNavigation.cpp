// Qt loads this test driver only for a desktop launch with -testability.
#include <QAbstractButton>
#include <QAction>
#include <QLabel>
#include <QAbstractItemView>
#include <QApplication>
#include <QEvent>
#include <QTest>
#include <QTimer>

#include <chrono>
#include <csignal>
#include <cstdio>

namespace {
void mark(const char *phase, bool success)
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
    std::fprintf(stdout, "boot-witness %s %lld %d\n", phase, static_cast<long long>(ns), success);
    std::fflush(stdout);
}

class Navigation final : public QObject {
public:
    using QObject::QObject;
    bool eventFilter(QObject *receiver, QEvent *event) override
    {
        if (event->type() != QEvent::Paint || !receiver->inherits("MainWindow")) return false;
        auto *window = qobject_cast<QWidget *>(receiver);
        if (!window || !window->isVisible()) return false;
        qApp->removeEventFilter(this);
        QTimer::singleShot(0, window, [window] {
            mark("frame", true);
            auto *button = window->findChild<QAbstractButton *>("navQueue");
            bool ok = button && button->isVisible() && button->isEnabled()
                && !button->isChecked() && !QApplication::activeModalWidget();
            if (ok) {
                QTest::mousePress(button, Qt::LeftButton);
                ok = button->isDown();
                QTest::mouseRelease(button, Qt::LeftButton);
                ok = ok && button->isChecked() && !QApplication::activeModalWidget();
            }
            const auto queueVisible = [window]() -> QWidget * {
                for (auto *widget : window->findChildren<QWidget *>())
                    if (widget->inherits("QueueScreen") && widget->isVisible()) return widget;
                return nullptr;
            };
            auto *loading = window->findChild<QLabel *>("StartupLoadingPage");
            const bool loadingQueue = loading && loading->isVisible() && loading->text() == "Loading queue…";
            mark("navigation", ok && (loadingQueue || queueVisible()));
            QAction *clear = nullptr;
            for (auto *action : window->findChildren<QAction *>())
                if (action->text() == "Clear queue") clear = action;
            const bool guarded = loadingQueue && clear && !clear->isEnabled();
            if (guarded) clear->trigger();
            mark("storage_guard", guarded);
            const int rows = qEnvironmentVariableIntValue("MUZAITEN_WITNESS_ROWS");
            const bool populated = QTest::qWaitFor([queueVisible, rows, clear] {
                auto *page = queueVisible();
                if (!page || !clear || !clear->isEnabled()) return false;
                for (auto *view : page->findChildren<QAbstractItemView *>())
                    if (view->isVisible() && view->model() && view->model()->rowCount() == rows) return true;
                return false;
            }, 20000);
            mark("restored", populated);
            std::raise(SIGTERM);
        });
        return false;
    }
};
}

extern "C" Q_DECL_EXPORT void qt_testability_init()
{
    qApp->installEventFilter(new Navigation(qApp));
}
