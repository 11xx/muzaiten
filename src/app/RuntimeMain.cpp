#include "app/AppPaths.h"
#include "app/ProfileArguments.h"
#include "app/RuntimeMain.h"
#include "app/ShutdownSignalGuard.h"
#include "app/StartupStorage.h"
#include "app/StoreGeneration.h"
#include "core/AllocatorTuning.h"
#include "core/PlaybackTiming.h"
#include "core/StartupTiming.h"
#include "core/ThreadJoin.h"
#include "core/TimingHistory.h"
#include "core/Track.h"
#include "core/Version.h"
#include "ipc/IpcServer.h"
#include "runtime/RuntimeHost.h"
#include "scanner/TagReader.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDebug>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QTextStream>
#include <QThread>
#include "native/ThreadPool.h"
#include <QThreadPool>
#include <QTimer>

#include <taglib/tdebuglistener.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <unistd.h>

namespace {

using namespace std::chrono;

class TagLibQtDebugListener final : public TagLib::DebugListener {
public:
    explicit TagLibQtDebugListener(bool verbose)
        : m_verbose(verbose)
    {
    }

    void printMessage(const TagLib::String &msg) override
    {
        if (!m_verbose) {
            return;
        }
        QString line = QStringLiteral("TagLib: %1").arg(QString::fromStdString(msg.to8Bit(true)).trimmed());
        const QString file = TagReader::currentScanFile();
        if (!file.isEmpty()) {
            line += QStringLiteral("  [while reading %1]").arg(file);
        }
        qWarning().noquote() << line;
    }

private:
    bool m_verbose = false;
};

void configureLogging(bool verbose)
{
    if (verbose) {
        QLoggingCategory::setFilterRules(QStringLiteral("muzaiten.*.debug=true\nmuzaiten.*.info=true"));
    } else {
        QLoggingCategory::setFilterRules(QStringLiteral("muzaiten.*.debug=false\nmuzaiten.*.info=false"));
    }
    static auto *tagLibListener = new TagLibQtDebugListener(verbose);
    TagLib::setDebugListener(tagLibListener);
}

StartupTiming::Clock::time_point processStart(StartupTiming::Clock::time_point mainEntry)
{
    QFile stat(QStringLiteral("/proc/self/stat"));
    if (!stat.open(QIODevice::ReadOnly)) return {};
    const auto record = stat.readAll();
    const auto fields = record.mid(record.lastIndexOf(')') + 2).split(' ');
    bool ok = false;
    const auto ticks = fields.value(19).toLongLong(&ok);
    const auto hz = sysconf(_SC_CLK_TCK);
    timespec boot{};
    if (!ok || hz <= 0 || clock_gettime(CLOCK_BOOTTIME, &boot) != 0) return {};
    const auto now = StartupTiming::Clock::now();
    const auto age = seconds(boot.tv_sec) + nanoseconds(boot.tv_nsec)
        - seconds(ticks / hz) - nanoseconds((ticks % hz) * 1'000'000'000 / hz);
    return std::min(mainEntry, now - age);
}

bool enableTrace()
{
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

void startTiming(StartupTiming::Clock::time_point mainEntry)
{
    StartupTiming::observe = [](const char *phase, qint64 us, bool ok) {
        TimingHistory::instance().startup(phase, us, ok);
    };
    PlaybackTiming::collecting = true;
    bool valid = false;
    const auto ns = qgetenv("MUZAITEN_START_NS").toLongLong(&valid);
    qunsetenv("MUZAITEN_START_NS");
    const StartupTiming::Clock::time_point supplied{nanoseconds(ns)};
    const auto origin = valid && ns > 0 && supplied <= mainEntry ? supplied : processStart(mainEntry);
    const bool known = origin != StartupTiming::Clock::time_point{};
    StartupTiming::origin = known ? origin : mainEntry;
    StartupTiming::print("exec_origin", StartupTiming::Clock::duration::zero(), known);
    StartupTiming::print("main", mainEntry - StartupTiming::origin, true);
}

} // namespace

int runMuzaitenRuntime(int argc, char *argv[])
{
    const auto mainEntry = StartupTiming::Clock::now();
    if (qgetenv("MUZAITEN_STARTUP_TIMING") == "1" && !enableTrace()) return 1;
    startTiming(mainEntry);
    muzaiten::AllocatorTuning::configureProcess();

    ProfileArguments::Selection profile;
    if (!profile.parse(argc, argv, false) || !profile.apply()) return 2;
    int kept = 1;
    for (int i = 1; i < argc; ++i) {
        if (!profile.consumed[static_cast<size_t>(i)]) argv[kept++] = argv[i];
    }
    argv[kept] = nullptr;
    argc = kept;

    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("muzaiten-runtime"));
    QCoreApplication::setApplicationVersion(QString::fromLatin1(muzaiten::buildVersion));
    QCoreApplication::setOrganizationName(QStringLiteral("11xx"));
    QCoreApplication::setOrganizationDomain(QStringLiteral("11xx.org"));
    app.setProperty("muzaiten.headlessRuntime", true);

    qRegisterMetaType<Track>("Track");
    qRegisterMetaType<QVector<Track>>("QVector<Track>");

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Standalone headless Muzaiten audio and library runtime"));
    parser.addHelpOption();
    parser.addVersionOption();
    const QCommandLineOption verboseOption(QStringLiteral("verbose"), QStringLiteral("Enable verbose debug logging."));
    const QCommandLineOption debugTelemetryOption(
        QStringLiteral("debug-telemetry"),
        QStringLiteral("Enable opt-in Tier A artwork provenance JSONL telemetry."));
    const QCommandLineOption checkStorageOption(
        QStringLiteral("check-storage"),
        QStringLiteral("Inspect storage paths and formats as JSON, without starting services."));
    const QCommandLineOption startupProbeOption(
        QStringLiteral("startup-probe"),
        QStringLiteral("Measure runtime startup, print JSON phases, and exit after readiness."));
    const QCommandLineOption jsonOption(QStringLiteral("json"), QStringLiteral("Print probe output as JSON."));
    parser.addOption(verboseOption);
    parser.addOption(debugTelemetryOption);
    parser.addOption(checkStorageOption);
    parser.addOption(startupProbeOption);
    parser.addOption(jsonOption);
    for (const auto &spec : ProfileArguments::sharedOptions) {
        QCommandLineOption option(
            QString::fromLatin1(spec.name.data() + 2),
            QString::fromLatin1(spec.description),
            spec.takesValue ? QStringLiteral("path") : QString());
        parser.addOption(option);
    }
    parser.process(app);

    const bool verbose = parser.isSet(verboseOption) || qEnvironmentVariableIsSet("MUZAITEN_VERBOSE");
    configureLogging(verbose);
    app.setProperty("muzaiten.verbose", verbose);
    if (parser.isSet(debugTelemetryOption)) {
        app.setProperty("muzaiten.debugTelemetry", true);
    }

    const bool checkStorage = parser.isSet(checkStorageOption);
    const bool startupProbe = parser.isSet(startupProbeOption);
    StartupTiming::mark("application_constructed");

    int exitCode = 0;
    try {
        const auto generation = StoreGeneration::process();
        StartupTiming::mark("generation_selected");

        if (checkStorage) {
            const auto health = StartupStorage::inspect(generation, !generation.selectedHistory());
            QTextStream(stdout) << QJsonDocument(health.json()).toJson(QJsonDocument::Compact) << '\n';
            exitCode = health.ok() ? 0 : 2;
            StartupTiming::mark("runtime_exit", exitCode == 0);
            return exitCode;
        }

        const QString stateDir = AppPaths::stateDir(generation.profile(), true);
        IpcServer::ProfileLock profileLock;
        if (!profileLock.acquire(stateDir)) {
            const QString msg = QStringLiteral(
                "Cannot own this profile. Another instance or maintenance operation may own it.");
            if (startupProbe) {
                const QJsonObject report{
                    {QStringLiteral("ok"), false},
                    {QStringLiteral("error"), msg},
                    {QStringLiteral("phases"), TimingHistory::instance().timeline()},
                };
                QTextStream(stdout) << QJsonDocument(report).toJson(QJsonDocument::Compact) << '\n';
            }
            QTextStream(stderr) << msg << '\n';
            StartupTiming::mark("runtime_exit", false);
            return 1;
        }

        int result = 0;
        bool quitting = false;
        bool poolStopping = false;
        QJsonObject probeResult;

        RuntimeHost host(&app);
        QTimer shutdownTimer(&app);
        shutdownTimer.setSingleShot(true);
        shutdownTimer.setInterval(8000);
        QObject::connect(&shutdownTimer, &QTimer::timeout, &app, [&result] {
            const int failure = result == 0 ? 1 : result;
            StartupTiming::mark("runtime_exit", false);
            std::_Exit(failure);
        });

        QTimer probeTimeout(&app);
        probeTimeout.setSingleShot(true);
        probeTimeout.setInterval(30000);

        const auto requestShutdown = [&quitting, &shutdownTimer, &probeTimeout, &host] {
            if (quitting) return;
            quitting = true;
            probeTimeout.stop();
            StartupTiming::mark("shutdown_requested");
            shutdownTimer.start();
            host.shutdown();
        };

        ShutdownSignalGuard shutdownSignals(&app, requestShutdown);

        QObject::connect(&host, &RuntimeHost::quitRequested, &app, requestShutdown);
        QObject::connect(&host, &RuntimeHost::environmentReady, &app, [](const RuntimeEnvironment &env) {
            QTextStream errors(stderr);
            for (const auto &warning : env.storageWarnings) {
                errors << warning << Qt::endl;
            }
        });
        QObject::connect(&host, &RuntimeHost::startupFailed, &app,
            [&result, &probeResult, startupProbe, &requestShutdown](const StartupStorage::Report &report) {
                QTextStream(stderr) << QJsonDocument(report.json()).toJson(QJsonDocument::Compact) << '\n';
                StartupTiming::mark("runtime_ready", false);
                result = 2;
                if (startupProbe && probeResult.isEmpty()) {
                    probeResult = {
                        {QStringLiteral("ok"), false},
                        {QStringLiteral("error"), report.summary()},
                        {QStringLiteral("phases"), TimingHistory::instance().timeline()},
                    };
                }
                requestShutdown();
            });
        QObject::connect(&host, &RuntimeHost::ready, &app,
            [startupProbe, &probeResult, &probeTimeout, &requestShutdown] {
                if (!startupProbe) return;
                probeTimeout.stop();
                probeResult = {
                    {QStringLiteral("ok"), true},
                    {QStringLiteral("phases"), TimingHistory::instance().timeline()},
                };
                requestShutdown();
            });
        QObject::connect(&host, &RuntimeHost::stopped, &app,
            [&app, &host, &shutdownTimer, &result, &poolStopping](bool clean) {
                if (!host.isDrained()) {
                    const int failure = result == 0 ? 1 : result;
                    StartupTiming::mark("runtime_exit", false);
                    std::_Exit(failure);
                }
                if (poolStopping) return;
                poolStopping = true;
                auto *join = QThread::create([] {
                    muzaiten::native::ThreadPool::global().waitForIdle();
                    QThreadPool::globalInstance()->waitForDone();
                });
                QObject::connect(join, &QThread::finished, join, [join] { ThreadJoin::deleteWhenJoined(join); });
                QObject::connect(join, &QObject::destroyed, &app, [&app, &shutdownTimer, &result, clean] {
                    shutdownTimer.stop();
                    app.exit(clean ? result : (result == 0 ? 1 : result));
                });
                join->start();
            });

        if (startupProbe) {
            QObject::connect(&probeTimeout, &QTimer::timeout, &app, [&probeResult, &result, &requestShutdown] {
                if (probeResult.isEmpty()) {
                    probeResult = {
                        {QStringLiteral("ok"), false},
                        {QStringLiteral("error"), QStringLiteral("Startup readiness timed out")},
                        {QStringLiteral("phases"), TimingHistory::instance().timeline()},
                    };
                }
                result = 1;
                requestShutdown();
            });
            probeTimeout.start();
        }

        host.start(generation);
        StartupTiming::mark("event_loop_start");
        exitCode = app.exec();
        if (startupProbe) {
            if (probeResult.isEmpty()) {
                probeResult = {
                    {QStringLiteral("ok"), false},
                    {QStringLiteral("error"), QStringLiteral("Startup ended before readiness")},
                    {QStringLiteral("phases"), TimingHistory::instance().timeline()},
                };
            }
            if (exitCode != 0) {
                probeResult.insert(QStringLiteral("ok"), false);
            }
            QTextStream(stdout) << QJsonDocument(probeResult).toJson(QJsonDocument::Compact) << '\n';
        }
        profileLock.release();
    } catch (const StoreGeneration::Refusal &failure) {
        StartupTiming::mark("generation_selected", false);
        const StartupStorage::Report report{
            {{QStringLiteral("generation"), failure.path, QString::fromUtf8(failure.what()), true}},
            QStringLiteral("selection"),
        };
        QTextStream(checkStorage ? stdout : stderr)
            << QJsonDocument(report.json()).toJson(QJsonDocument::Compact) << '\n';
        exitCode = 2;
    }

    StartupTiming::mark("runtime_exit", exitCode == 0);
    return exitCode;
}
