// Qt loads this test driver only for a desktop launch with -testability.
#include <QAbstractButton>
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
            QWidget *page = nullptr;
            for (auto *widget : window->findChildren<QWidget *>())
                if (widget->inherits("QueueScreen") && widget->isVisible()) page = widget;
            mark("navigation", ok && page);
            const int rows = qEnvironmentVariableIntValue("MUZAITEN_WITNESS_ROWS");
            const bool populated = page && QTest::qWaitFor([page, rows] {
                for (auto *view : page->findChildren<QAbstractItemView *>())
                    if (view->isVisible() && view->model() && view->model()->rowCount() == rows) return true;
                return false;
            }, 3000);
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
