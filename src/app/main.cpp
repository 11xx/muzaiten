#include "app/MuzaitenApplication.h"
#include "app/ProfileArguments.h"
#include "core/AllocatorTuning.h"
#include "core/ThreadGuard.h"
#include "core/StartupTiming.h"
#include "core/PlaybackTiming.h"

#include <QFile>
#include <QEvent>
#include <QPointer>
#include <QThread>
#include <QWidget>
#include <QWindow>
#include <algorithm>
#include <ctime>
#include <fcntl.h>
#include <unistd.h>

namespace {
using namespace std::chrono;

// Linux reports process birth in ticks since boot, including time spent suspended.
StartupTiming::Clock::time_point processStart(StartupTiming::Clock::time_point main)
{
    QFile stat(QStringLiteral("/proc/self/stat"));
    if (!stat.open(QIODevice::ReadOnly)) return {};
    const auto record = stat.readAll();
    const auto fields = record.mid(record.lastIndexOf(')') + 2).split(' ');
    bool ok = false;
    const auto ticks = fields.value(19).toLongLong(&ok); // field 22, following pid and comm
    const auto hz = sysconf(_SC_CLK_TCK);
    timespec boot{};
    if (!ok || hz <= 0 || clock_gettime(CLOCK_BOOTTIME, &boot) != 0) return {};
    const auto now = StartupTiming::Clock::now();
    const auto age = seconds(boot.tv_sec) + nanoseconds(boot.tv_nsec)
        - seconds(ticks / hz) - nanoseconds((ticks % hz) * 1'000'000'000 / hz);
    return std::min(main, now - age);
}

bool enableTrace()
{
    // Library, helper and storage diagnostics can include private profile data.
    // The trace descriptor is private to this process and closes on exec.
    const int output = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3);
    const int sink = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (output < 0 || sink < 0 || dup2(sink, STDERR_FILENO) < 0) {
        if (output >= 0) close(output);
        if (sink >= 0) close(sink);
        std::fputs("startup timing_output 0.000 0\n", stderr);
        return false;
    }
    close(sink);
    StartupTiming::descriptor = output;
    PlaybackTiming::descriptor = output;
    StartupTiming::enabled = true;
    return true;
}

void startTiming(StartupTiming::Clock::time_point main)
{
    StartupTiming::observe = [](const char *phase, qint64 us, bool ok) {
        TimingHistory::instance().startup(phase, us, ok);
    };
    PlaybackTiming::collecting = true;
    bool valid = false;
    const auto ns = qgetenv("MUZAITEN_START_NS").toLongLong(&valid);
    qunsetenv("MUZAITEN_START_NS");
    const StartupTiming::Clock::time_point supplied{nanoseconds(ns)};
    auto origin = valid && ns > 0 && supplied <= main ? supplied : processStart(main);
    const bool known = origin != StartupTiming::Clock::time_point{};
    StartupTiming::origin = known ? origin : main;
    StartupTiming::print("exec_origin", StartupTiming::Clock::duration::zero(), known);
    StartupTiming::print("main", main - StartupTiming::origin, true);
}

class TimedApplication final : public MuzaitenApplication {
public:
    using MuzaitenApplication::MuzaitenApplication;
    bool notify(QObject *receiver, QEvent *event) override
    {
        if (QThread::currentThread() != thread() || inputHandled)
            return QApplication::notify(receiver, event);
        const auto type = event->type();
        if (!frame && type == QEvent::Paint
            && (receiver->inherits("MainWindow") || receiver->inherits("RemoteRuntimeWindow")
                || receiver->property("muzaiten.primaryWindow").toBool()))
            window = qobject_cast<QWidget *>(receiver);
        const bool input = frame && window && (type == QEvent::MouseButtonPress
            || type == QEvent::MouseButtonRelease || type == QEvent::KeyPress || type == QEvent::TouchBegin)
            && window->isVisible() && !activeModalWidget()
            && ((receiver->isWidgetType() && static_cast<QWidget *>(receiver)->window() == window)
                || receiver == window->windowHandle());
        const bool handled = QApplication::notify(receiver, event);
        if (!frame && window && window->isVisible()
            && ((type == QEvent::Expose && receiver == window->windowHandle())
                || (type == QEvent::UpdateRequest && receiver == window))) {
            frame = true;
            StartupTiming::mark("first_frame");
            QMetaObject::invokeMethod(this, [this] {
                StartupTiming::mark("frame_event_loop_ready");
                StartupTiming::finish(StartupTiming::FrameLoop);
            }, Qt::QueuedConnection);
        }
        if (input && handled && event->isAccepted() && !inputHandled) {
            inputHandled = true;
            StartupTiming::mark("first_input_handled");
            StartupTiming::finish(StartupTiming::Input);
        }
        return handled;
    }
private:
    QPointer<QWidget> window;
    bool frame = false;
    bool inputHandled = false;
};
}

int main(int argc, char *argv[])
{
    const auto mainEntry = StartupTiming::Clock::now();
    if (qgetenv("MUZAITEN_STARTUP_TIMING") == "1" && !enableTrace()) return 1;
    startTiming(mainEntry);
    muzaiten::AllocatorTuning::configureProcess();
    for (int i = 1; i < argc; ++i) {
        if (QByteArray(argv[i]) == "--check-storage") qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    const auto run = [](MuzaitenApplication &app) {
        ThreadGuard::markGuiThread();
        return app.run();
    };
    ProfileArguments::Selection profile;
    if (!profile.parse(argc, argv, false) || !profile.apply()) return 2;
    int kept = 1;
    for (int i = 1; i < argc; ++i)
        if (!profile.consumed[i]) argv[kept++] = argv[i];
    argv[kept] = nullptr;
    argc = kept;
    TimedApplication app(argc, argv);
    const int result = run(app);
    StartupTiming::mark("desktop_exit", result == 0);
    return result;
}
