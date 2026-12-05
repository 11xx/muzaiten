#include "app/MuzaitenApplication.h"
#include "core/StartupTiming.h"
#include "core/TimingHistory.h"

#include "app/ShutdownSignalGuard.h"

#include <cstdlib>
#include "app/DesktopControl.h"
#include "core/Version.h"
#include "ui/DesktopShell.h"
#include "ui/MainWindow.h"
#include "runtime/CoreClient.h"
#include "app/StartupStorage.h"
#include "domain/CoreStore.h"
#include "app/StoreGeneration.h"
#include "app/DemoScreens.h"
#include "core/Track.h"
#include "ipc/IpcSocket.h"
#include "scanner/TagReader.h"
#include "ui/CheckpointRestoreDialog.h"
#include "ui/MenuHighlightStyle.h"
#include "ui/LegacyAdoptionDialog.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QIcon>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QMouseEvent>
#include <QLocalSocket>
#include <QLoggingCategory>
#include <QPointer>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTimer>
#include <QMessageBox>
#include <QProcess>
#include <functional>
#include <QTextStream>

#include <taglib/tdebuglistener.h>

namespace {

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
        // TagLib calls this synchronously on the thread doing the read, so the
        // thread-local current file attributes each warning to its source.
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

QSize parseDemoSize(const QString &value)
{
    const QString normalized = value.trimmed().toLower();
    const QStringList parts = normalized.split(QLatin1Char('x'));
    if (parts.size() != 2) {
        return QSize(1440, 900);
    }
    bool widthOk = false;
    bool heightOk = false;
    const int width = parts.at(0).toInt(&widthOk);
    const int height = parts.at(1).toInt(&heightOk);
    if (!widthOk || !heightOk || width < 800 || height < 500) {
        return QSize(1440, 900);
    }
    return QSize(width, height);
}

QStringList parseDemoThemes(const QStringList &values)
{
    QStringList themes;
    for (const QString &value : values) {
        const QString normalizedSeparators = QString(value).replace(QLatin1Char(','), QLatin1Char('\n'));
        for (const QString &theme : normalizedSeparators.split(QRegularExpression(QStringLiteral("[\\r\\n\\t ]+")), Qt::SkipEmptyParts)) {
            themes.push_back(theme.trimmed());
        }
    }
    themes.removeDuplicates();
    return themes;
}

} // namespace

MuzaitenApplication::MuzaitenApplication(int &argc, char **argv)
    : QApplication(argc, argv)
{
    StartupTiming::mark("qt_platform_ready");
    MenuHighlightStyle::installAsApplicationStyle(MenuHighlightStyle::Emphasis::Soft);
    QCoreApplication::setApplicationName(QStringLiteral(MUZAITEN_APP_NAME));
    QCoreApplication::setApplicationVersion(QString::fromLatin1(muzaiten::buildVersion));
    QCoreApplication::setOrganizationName(QStringLiteral("11xx"));
    QCoreApplication::setOrganizationDomain(QStringLiteral("11xx.org"));
    const QString desktopFile = QStringLiteral(MUZAITEN_APP_ID ".desktop");
    if (!QStandardPaths::locate(QStandardPaths::ApplicationsLocation, desktopFile).isEmpty()) {
        setDesktopFileName(QStringLiteral(MUZAITEN_APP_ID));
    }

    StartupTiming::mark("qt_style_ready");
    auto icon = QIcon::fromTheme(QStringLiteral(MUZAITEN_APP_ID));
    if (icon.isNull()) icon = QIcon(QStringLiteral(":/icons/muzaiten.svg"));
    setWindowIcon(icon);

    StartupTiming::mark("qt_icon_theme_ready");
    qRegisterMetaType<Track>("Track");
    qRegisterMetaType<QVector<Track>>("QVector<Track>");
    configureCommandLine();
    StartupTiming::mark("application_constructed");
}

// Single-instance check, scoped to the resolved state dir: instances with
// different state roots (dev-state, agent-state, ...) use different sockets
// and stay fully isolated, but launching a second copy against the same state
// just raises the running one's window — two processes sharing one set of
// sqlite stores would corrupt each other's view of the world.
bool MuzaitenApplication::raiseRunningInstance(const QString &stateDir, const QString &generationId)
{
    QLocalSocket socket;
    socket.connectToServer(IpcSocket::controlPath(stateDir));
    if (!socket.waitForConnected(500)) {
        socket.abort();
        socket.connectToServer(IpcSocket::serverPath(stateDir));
        if (!socket.waitForConnected(500)) return false;
    }
    QJsonObject request{{QStringLiteral("command"), QStringLiteral("raise")}};
    if (!generationId.isEmpty())
        request.insert(QStringLiteral("args"), QJsonObject{{QStringLiteral("store_generation"), generationId}});
    socket.write(QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n');
    socket.waitForBytesWritten(1000);
    if (!generationId.isEmpty()) {
        if (!socket.canReadLine()) socket.waitForReadyRead(1000);
        const auto response = QJsonDocument::fromJson(socket.readLine()).object();
        if (response.value(QStringLiteral("status")).toObject().value(QStringLiteral("generation")) != generationId)
            throw StoreGeneration::Refusal(stateDir, QStringLiteral("The running instance has a different store generation"));
    }
    return true;
}

int MuzaitenApplication::run() try
{
    if (property("muzaiten.legacyAdoption").toBool()) {
        qputenv("MUZAITEN_STORE_GENERATION", "legacy");
        const auto profile = StoreGeneration::process({}, StoreGeneration::DomainSelection::LegacyBridge);
        profile.checkAdoptionProfile();
        return LegacyAdoptionDialog::run(profile.profile());
    }
    if (property("muzaiten.checkpointRestore").toBool()) {
        const auto profile = AppPaths::resolveProfile();
        if (profile.root.isEmpty()) {
            (void)StorePaths::ordinaryDataRoot(profile);
        } else {
            (void)StorePaths::isolatedRoot(profile);
        }
        return CheckpointRestoreDialog::run(profile, property("muzaiten.recoveryFolder").toString());
    }
    const auto generation = StoreGeneration::process();
    StartupTiming::mark("generation_selected");
    const auto core = generation.selectedCore();
    if (property("muzaiten.checkStorage").toBool()) {
        const auto health = StartupStorage::inspect(generation, !generation.selectedHistory());
        QTextStream(stdout) << QJsonDocument(health.json()).toJson(QJsonDocument::Compact) << '\n';
        return health.ok() ? 0 : 2;
    }
    const QString demoScreensDir = property("muzaiten.demoScreensDir").toString().trimmed();
    const bool startupProbe = property("muzaiten.startupProbe").toBool();
    if (!demoScreensDir.isEmpty()) {
        const bool isolated = !property("muzaiten.stateRoot").toString().trimmed().isEmpty()
            || property("muzaiten.devState").toBool() || qEnvironmentVariableIsSet("MUZAITEN_STATE_ROOT")
            || qEnvironmentVariableIsSet("MUZAITEN_DEV_STATE");
        if (!isolated) {
            qCritical("refusing --demo-screens without an isolated state root");
            return 2;
        }
        qputenv("MUZAITEN_DEMO_SILENT_AUDIO", "1");
    }
    const auto stateDir = AppPaths::stateDir(generation.profile(), true);
    const auto generationId = core ? QString::fromStdString(core->generationId().text()) : QString();
    DesktopControl control(stateDir, generationId);
    if (!control.listen()) {
        if (!startupProbe && qgetenv("MUZAITEN_REFUSE_SECOND_INSTANCE") != "1" && demoScreensDir.isEmpty()
            && raiseRunningInstance(stateDir, generationId)) {
            StartupTiming::mark("existing_instance_raised");
            qInfo("muzaiten is already running against this state root; raised its window instead.");
            return 0;
        }
        QTextStream(stderr) << "Cannot own this profile. Another instance or maintenance operation may own it.\n";
        return 1;
    }
    int result = 0;
    bool restarting = false;
    bool adopting = false;
    bool shutdownRequested = false;
    QPointer<DesktopShell> activeShell;
    QJsonObject probeResult;
    control.uiState = [&activeShell] {
        return activeShell && activeShell->window() ? activeShell->window()->uiState()
            : QJsonObject{{QStringLiteral("section"), QJsonValue(QJsonValue::Null)},
                          {QStringLiteral("views"), QJsonArray{}}, {QStringLiteral("dialog"), QJsonValue(QJsonValue::Null)},
                          {QStringLiteral("banners"), QJsonArray{}}, {QStringLiteral("window_visible"), false},
                          {QStringLiteral("offscreen"), qApp->platformName() == QStringLiteral("offscreen")}};
    };
    control.navigate = [&activeShell](const QString &target) {
        return activeShell && activeShell->window() && activeShell->window()->navigateTarget(target);
    };
    const auto shutdown = [this, &activeShell, &restarting, &adopting, &shutdownRequested] {
        shutdownRequested = true;
        restarting = false;
        adopting = false;
        if (activeShell) {
            activeShell->quit();
        } else {
            quit();
        }
    };
    ShutdownSignalGuard shutdownSignals(this, shutdown);
    connect(&control, &DesktopControl::shutdownRequested, this, shutdown);
    connect(&control, &DesktopControl::raiseRequested, this, [&activeShell] {
        if (activeShell) activeShell->showWindow();
    });
    std::function<void()> start;
    start = [this, &control, &start, &result, &restarting, &generation, &adopting, &shutdownRequested, &activeShell, demoScreensDir] {
        auto *shell = new DesktopShell(this);
        activeShell = shell;
        if (demoScreensDir.isEmpty()) {
            try {
                generation.checkAdoptionProfile();
                shell->enableLegacyAdoption();
            } catch (const StoreGeneration::Refusal &) {
                // Mixed path overrides do not identify a single adoption source.
            }
        }
        connect(shell, &DesktopShell::legacyAdoptionRequested, this, [&adopting] { adopting = true; });
        connect(shell, &DesktopShell::stopped, this, [this, shell, &control, &start, &result, &restarting, &adopting, &shutdownRequested, &activeShell, &generation](bool clean) {
            if (!shell->isDrained()) {
                const int failure = result == 0 ? 1 : result;
                // The deadline expired with a live worker. Keep the profile
                // lock and Qt globals alive until the kernel exits the process.
                emit control.finished(failure);
                StartupTiming::mark("desktop_exit", false);
                std::_Exit(failure);
            }
            if (activeShell == shell) {
                activeShell.clear();
            }
            shell->deleteLater();
            if (restarting && !shutdownRequested) { restarting = false; start(); }
            else {
                if (adopting && clean && !shutdownRequested) {
                    const auto &profile = generation.profile();
                    if (!QProcess::startDetached(applicationFilePath(), {QStringLiteral("--legacy-adoption"),
                            QStringLiteral("--state-root"), profile.root, QStringLiteral("--data-dir"), profile.data,
                            QStringLiteral("--state-dir"), profile.state, QStringLiteral("--cache-dir"), profile.cache,
                            QStringLiteral("--config-dir"), profile.config}))
                        result = 1;
                }
                exit(clean ? result : result == 0 ? 1 : result);
            }
        });
        connect(shell, &DesktopShell::startupFailed, this, [this, shell, &result, &restarting, demoScreensDir](const StartupStorage::Report &report) {
            QTextStream(stderr) << QJsonDocument(report.json()).toJson(QJsonDocument::Compact) << '\n';
            StartupTiming::mark("runtime_ready", false);
            result = 2;
            if (platformName() == QStringLiteral("offscreen") || platformName() == QStringLiteral("minimal") || !demoScreensDir.isEmpty()) {
                shell->quit();
                return;
            }
            auto *dialog = new QMessageBox(QMessageBox::Critical, QStringLiteral("Storage unavailable"),
                report.summary(), QMessageBox::Retry | QMessageBox::Close);
            dialog->setAttribute(Qt::WA_DeleteOnClose);
            dialog->setTextFormat(Qt::PlainText);
            dialog->setDefaultButton(QMessageBox::Close);
            connect(dialog, &QDialog::finished, shell, [shell, &restarting, &result](int answer) {
                restarting = answer == QMessageBox::Retry;
                if (restarting) result = 0;
                shell->quit();
            });
            dialog->open();
        });
        connect(shell, &DesktopShell::ready, this, [this, shell, demoScreensDir, &result] {
            QTextStream errors(stderr);
            for (const auto &warning : shell->client()->environment().storageWarnings)
                errors << warning << Qt::endl;
            if (demoScreensDir.isEmpty()) return;
            DemoScreens::Options options;
            options.outputDir = demoScreensDir;
            options.searchQuery = property("muzaiten.demoSearch").toString();
            options.artistName = property("muzaiten.demoArtist").toString();
            options.albumTitle = property("muzaiten.demoAlbum").toString();
            options.libraryTrack = property("muzaiten.demoLibraryTrack").toString();
            options.queueTrack = property("muzaiten.demoQueueTrack").toString();
            options.playlistName = property("muzaiten.demoPlaylistName").toString();
            options.playlistTrack = property("muzaiten.demoPlaylistTrack").toString();
            options.fileExplorerLibraryPath = property("muzaiten.demoFileExplorerLibraryPath").toString();
            options.fileExplorerLibraryTrack = property("muzaiten.demoFileExplorerLibraryTrack").toString();
            options.fileExplorerSystemPath = property("muzaiten.demoFileExplorerSystemPath").toString();
            options.fileExplorerSystemTrack = property("muzaiten.demoFileExplorerSystemTrack").toString();
            options.nowPlayingQuery = property("muzaiten.demoNowPlaying").toString();
            options.colorSchemes = property("muzaiten.demoThemes").toStringList();
            options.windowSize = property("muzaiten.demoSize").toSize();
            options.nowPlaying = property("muzaiten.demoNowPlayingState").toString() == QStringLiteral("playing");
            options.searchVideo = property("muzaiten.demoSearchVideo").toBool();
            options.searchKeyDelayMs = property("muzaiten.demoSearchDelayMs").toInt();
            options.nowPlayingPositionRatio = property("muzaiten.demoNowPlayingPosition").toDouble();
            DemoScreens::capture(*shell, options, [shell, &result](bool ok, const QString &error) {
                if (!ok) qCritical().noquote() << error;
                result = ok ? 0 : 1;
                shell->quit();
            });
        });
        shell->start(generation);
    };
    start();
    QTimer probeTimer;
    if (startupProbe) {
        QElapsedTimer deadline;
        deadline.start();
        bool inputPosted = false;
        connect(&probeTimer, &QTimer::timeout, this, [this, &probeTimer, &activeShell, &probeResult, &result,
                                                      &deadline, &inputPosted, &shutdown] {
            const auto rows = TimingHistory::instance().timeline();
            const auto reached = [&rows](const QString &name) {
                for (const auto &row : rows) {
                    const auto phase = row.toObject();
                    if (phase.value(QStringLiteral("phase")) == name && phase.value(QStringLiteral("ok")).toBool()) return true;
                }
                return false;
            };
            const bool input = property("muzaiten.probeInput").toBool();
            if (input && !inputPosted && reached(QStringLiteral("first_frame")) && activeShell && activeShell->window()) {
                if (auto *button = activeShell->window()->findChild<QWidget *>(QStringLiteral("navQueue"))) {
                    inputPosted = true;
                    const QPointF global = button->mapToGlobal(QPoint(8, 8));
                    QCoreApplication::postEvent(button, new QMouseEvent(QEvent::MouseButtonPress,
                        QPointF(8, 8), global, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier));
                    QCoreApplication::postEvent(button, new QMouseEvent(QEvent::MouseButtonRelease,
                        QPointF(8, 8), global, Qt::LeftButton, Qt::NoButton, Qt::NoModifier));
                }
            }
            if (reached(QStringLiteral("runtime_ready")) && reached(QStringLiteral("frame_event_loop_ready"))
                && (!input || reached(QStringLiteral("first_input_handled")))) {
                probeTimer.stop();
                probeResult = {{QStringLiteral("ok"), true}, {QStringLiteral("phases"), rows}};
                shutdown();
            } else if (deadline.elapsed() >= 30000) {
                probeTimer.stop();
                probeResult = {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("Startup readiness timed out")},
                               {QStringLiteral("phases"), rows}};
                result = 1;
                shutdown();
            }
        });
        probeTimer.start(20);
    }
    StartupTiming::mark("event_loop_start");
    const int exitCode = exec();
    if (startupProbe) {
        if (probeResult.isEmpty()) probeResult = {{QStringLiteral("ok"), false},
            {QStringLiteral("error"), QStringLiteral("Startup ended before readiness")},
            {QStringLiteral("phases"), TimingHistory::instance().timeline()}};
        if (exitCode != 0) probeResult.insert(QStringLiteral("ok"), false);
        QTextStream(stdout) << QJsonDocument(probeResult).toJson(QJsonDocument::Compact) << '\n';
    }
    emit control.finished(exitCode);
    return exitCode;
} catch (const StoreGeneration::Refusal &failure) {
    StartupTiming::mark("generation_selected", false);
    const StartupStorage::Report report{{{QStringLiteral("generation"), failure.path,
        QString::fromUtf8(failure.what()), true}}, QStringLiteral("selection")};
    QTextStream(property("muzaiten.checkStorage").toBool() ? stdout : stderr)
        << QJsonDocument(report.json()).toJson(QJsonDocument::Compact) << '\n';
    return 2;
}

void MuzaitenApplication::configureCommandLine()
{
    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Native Linux music player"));
    parser.addHelpOption();
    QCommandLineOption checkStorage(QStringLiteral("check-storage"), QStringLiteral("Inspect storage paths and formats as JSON, without starting services."));
    parser.addOption(checkStorage);
    const QCommandLineOption noTray(QStringLiteral("no-tray"), QStringLiteral("Do not create a system tray icon."));
    parser.addOption(noTray);
    const QCommandLineOption forceTray(QStringLiteral("tray"), QStringLiteral("Create a tray icon even on an offscreen platform."));
    parser.addOption(forceTray);
    const QCommandLineOption startupProbeOption(QStringLiteral("startup-probe"), QStringLiteral("Measure startup and exit after readiness."));
    const QCommandLineOption probeInputOption(QStringLiteral("input"), QStringLiteral("Include synthetic input in the startup probe."));
    const QCommandLineOption probeJsonOption(QStringLiteral("json"), QStringLiteral("Print probe output as JSON."));
    parser.addOption(startupProbeOption);
    parser.addOption(probeInputOption);
    parser.addOption(probeJsonOption);
    const QCommandLineOption legacyAdoption(QStringLiteral("legacy-adoption"),
        QStringLiteral("Open legacy adoption for the resolved installation without starting the player."));
    parser.addOption(legacyAdoption);
    const QCommandLineOption checkpointRestore(QStringLiteral("checkpoint-restore"),
        QStringLiteral("Open offline checkpoint restore for the resolved installation without starting the player."));
    parser.addOption(checkpointRestore);
    const QCommandLineOption recoveryFolderOption(QStringLiteral("recovery-folder"),
        QStringLiteral("Initial recovery directory for --checkpoint-restore."), QStringLiteral("path"));
    parser.addOption(recoveryFolderOption);
    parser.addVersionOption();

    QStringList verboseNames;
    verboseNames << QStringLiteral("verbose");
    const QCommandLineOption verboseOption(verboseNames, QStringLiteral("Enable verbose debug logging."));
    // Path overrides. Default is XDG; these provide explicit, full customization.
    const QCommandLineOption stateRootOption(QStringLiteral("state-root"), QStringLiteral("Store all data/state/cache/config under <path>/{data,state,cache,config}."), QStringLiteral("path"));
    // Dev-only shortcut; functional but kept out of --help (HiddenFromHelp).
    QCommandLineOption devStateOption(QStringLiteral("dev-state"), QStringLiteral("Shortcut for --state-root ./dev-state (relative to the current directory)."));
    devStateOption.setFlags(QCommandLineOption::HiddenFromHelp);
    const QCommandLineOption dataDirOption(QStringLiteral("data-dir"), QStringLiteral("Override the data directory (library database)."), QStringLiteral("path"));
    const QCommandLineOption stateDirOption(QStringLiteral("state-dir"), QStringLiteral("Override the state directory (UI prefs, session, pending scrobbles)."), QStringLiteral("path"));
    const QCommandLineOption cacheDirOption(QStringLiteral("cache-dir"), QStringLiteral("Override the cache directory (artwork)."), QStringLiteral("path"));
    const QCommandLineOption configDirOption(QStringLiteral("config-dir"), QStringLiteral("Override the config directory (holds muzaiten.conf)."), QStringLiteral("path"));
    QCommandLineOption demoScreensOption(QStringLiteral("demo-screens"), QStringLiteral("Hidden: capture publishing screenshots into <dir> and exit."), QStringLiteral("dir"));
    demoScreensOption.setFlags(QCommandLineOption::HiddenFromHelp);
    QCommandLineOption demoSearchOption(QStringLiteral("demo-search"), QStringLiteral("Hidden: query to type before the search screenshot."), QStringLiteral("query"));
    demoSearchOption.setFlags(QCommandLineOption::HiddenFromHelp);
    QCommandLineOption demoSearchVideoOption(QStringLiteral("demo-search-video"), QStringLiteral("Hidden: record typed search frames to 02-search.mp4."));
    demoSearchVideoOption.setFlags(QCommandLineOption::HiddenFromHelp);
    QCommandLineOption demoSearchDelayOption(QStringLiteral("demo-search-delay-ms"), QStringLiteral("Hidden: per-key search video delay in milliseconds."), QStringLiteral("ms"));
    demoSearchDelayOption.setFlags(QCommandLineOption::HiddenFromHelp);
    QCommandLineOption demoArtistOption(QStringList{QStringLiteral("demo-library-artist"), QStringLiteral("demo-artist")}, QStringLiteral("Hidden: select an album artist before the library screenshot."), QStringLiteral("name"));
    demoArtistOption.setFlags(QCommandLineOption::HiddenFromHelp);
    QCommandLineOption demoAlbumOption(QStringList{QStringLiteral("demo-library-album"), QStringLiteral("demo-album")}, QStringLiteral("Hidden: highlight an album before the library screenshot."), QStringLiteral("title"));
    demoAlbumOption.setFlags(QCommandLineOption::HiddenFromHelp);
    QCommandLineOption demoLibraryTrackOption(QStringLiteral("demo-library-track"), QStringLiteral("Hidden: select a library demo track."), QStringLiteral("query"));
    QCommandLineOption demoQueueTrackOption(QStringLiteral("demo-queue-track"), QStringLiteral("Hidden: select a queue demo track."), QStringLiteral("query"));
    demoLibraryTrackOption.setFlags(QCommandLineOption::HiddenFromHelp);
    demoQueueTrackOption.setFlags(QCommandLineOption::HiddenFromHelp);
    QCommandLineOption demoPlaylistNameOption(QStringLiteral("demo-playlist-name"), QStringLiteral("Hidden: select a demo playlist."), QStringLiteral("name"));
    QCommandLineOption demoPlaylistTrackOption(QStringLiteral("demo-playlist-track"), QStringLiteral("Hidden: highlight a demo playlist track."), QStringLiteral("query"));
    QCommandLineOption demoFileExplorerLibraryPathOption(QStringLiteral("demo-file-explorer-library-path"), QStringLiteral("Hidden: open a library explorer directory."), QStringLiteral("path"));
    QCommandLineOption demoFileExplorerLibraryTrackOption(QStringLiteral("demo-file-explorer-library-track"), QStringLiteral("Hidden: highlight a library explorer track."), QStringLiteral("query"));
    QCommandLineOption demoFileExplorerSystemPathOption(QStringLiteral("demo-file-explorer-system-path"), QStringLiteral("Hidden: open a system explorer directory."), QStringLiteral("path"));
    QCommandLineOption demoFileExplorerSystemTrackOption(QStringLiteral("demo-file-explorer-system-track"), QStringLiteral("Hidden: highlight a system explorer track."), QStringLiteral("query"));
    for (auto *option : {&demoPlaylistNameOption, &demoPlaylistTrackOption, &demoFileExplorerLibraryPathOption, &demoFileExplorerLibraryTrackOption, &demoFileExplorerSystemPathOption, &demoFileExplorerSystemTrackOption}) {
        option->setFlags(QCommandLineOption::HiddenFromHelp);
    }
    QCommandLineOption demoThemeOption(QStringLiteral("demo-theme"), QStringLiteral("Hidden: capture a color scheme: light, dark, or both. Repeatable."), QStringLiteral("theme"));
    demoThemeOption.setFlags(QCommandLineOption::HiddenFromHelp);
    QCommandLineOption demoSizeOption(QStringLiteral("demo-size"), QStringLiteral("Hidden: screenshot window size, for example 1440x900."), QStringLiteral("size"));
    demoSizeOption.setFlags(QCommandLineOption::HiddenFromHelp);
    QCommandLineOption demoNowPlayingOption(QStringLiteral("demo-now-playing"), QStringLiteral("Hidden: present the first track matching <query> in the player bar."), QStringLiteral("query"));
    demoNowPlayingOption.setFlags(QCommandLineOption::HiddenFromHelp);
    QCommandLineOption demoNowPlayingStateOption(QStringLiteral("demo-now-playing-state"), QStringLiteral("Hidden: player-bar visual state, playing or paused."), QStringLiteral("state"));
    demoNowPlayingStateOption.setFlags(QCommandLineOption::HiddenFromHelp);
    QCommandLineOption demoNowPlayingPositionOption(QStringLiteral("demo-now-playing-position"), QStringLiteral("Hidden: player-bar progress ratio, 0.0 to 1.0."), QStringLiteral("ratio"));
    demoNowPlayingPositionOption.setFlags(QCommandLineOption::HiddenFromHelp);
    parser.addOption(verboseOption);
    parser.addOption(stateRootOption);
    parser.addOption(devStateOption);
    parser.addOption(dataDirOption);
    parser.addOption(stateDirOption);
    parser.addOption(cacheDirOption);
    parser.addOption(configDirOption);
    parser.addOption(demoScreensOption);
    parser.addOption(demoSearchOption);
    parser.addOption(demoSearchVideoOption);
    parser.addOption(demoSearchDelayOption);
    parser.addOption(demoArtistOption);
    parser.addOption(demoAlbumOption);
    parser.addOption(demoLibraryTrackOption);
    parser.addOption(demoQueueTrackOption);
    parser.addOption(demoPlaylistNameOption);
    parser.addOption(demoPlaylistTrackOption);
    parser.addOption(demoFileExplorerLibraryPathOption);
    parser.addOption(demoFileExplorerLibraryTrackOption);
    parser.addOption(demoFileExplorerSystemPathOption);
    parser.addOption(demoFileExplorerSystemTrackOption);
    parser.addOption(demoThemeOption);
    parser.addOption(demoSizeOption);
    parser.addOption(demoNowPlayingOption);
    parser.addOption(demoNowPlayingStateOption);
    parser.addOption(demoNowPlayingPositionOption);
    parser.process(*this);

    const bool verbose = parser.isSet(verboseOption) || qEnvironmentVariableIsSet("MUZAITEN_VERBOSE");
    configureLogging(verbose);
    setProperty("muzaiten.verbose", verbose);

    // Store CLI-flag-derived overrides as properties; AppPaths applies the full
    // precedence (flag > env > combined root > XDG default) and reads env vars.
    const QString cliRoot = parser.value(stateRootOption).trimmed();
    if (!cliRoot.isEmpty()) {
        setProperty("muzaiten.stateRoot", QDir(cliRoot).absolutePath());
    }
    setProperty("muzaiten.devState", parser.isSet(devStateOption));
    const auto setDirProperty = [this, &parser](const QCommandLineOption &option, const char *property) {
        const QString value = parser.value(option).trimmed();
        if (!value.isEmpty()) {
            setProperty(property, QDir(value).absolutePath());
        }
    };
    setDirProperty(dataDirOption, "muzaiten.dataDir");
    setDirProperty(stateDirOption, "muzaiten.stateDir");
    setDirProperty(cacheDirOption, "muzaiten.cacheDir");
    setDirProperty(configDirOption, "muzaiten.configDir");

    setProperty("muzaiten.checkStorage", parser.isSet(checkStorage));
    setProperty("muzaiten.startupProbe", parser.isSet(startupProbeOption));
    setProperty("muzaiten.probeInput", parser.isSet(probeInputOption));
    const bool trayForced = parser.isSet(forceTray) && !parser.isSet(noTray);
    setProperty("muzaiten.trayForced", trayForced);
    setProperty("muzaiten.trayEnabled", trayForced || (!parser.isSet(noTray)
        && platformName() != QStringLiteral("offscreen") && platformName() != QStringLiteral("minimal")));
    setProperty("muzaiten.legacyAdoption", parser.isSet(legacyAdoption));
    setProperty("muzaiten.checkpointRestore", parser.isSet(checkpointRestore));
    const QString recoveryFolder = parser.value(recoveryFolderOption).trimmed();
    if (!recoveryFolder.isEmpty()) {
        setProperty("muzaiten.recoveryFolder", QDir(recoveryFolder).absolutePath());
    }
    const QString demoScreensDir = parser.value(demoScreensOption).trimmed();
    if (!demoScreensDir.isEmpty()) {
        setProperty("muzaiten.demoScreensDir", QDir(demoScreensDir).absolutePath());
    }
    const QString demoSearch = parser.value(demoSearchOption).trimmed();
    if (!demoSearch.isEmpty()) {
        setProperty("muzaiten.demoSearch", demoSearch);
    }
    setProperty("muzaiten.demoSearchVideo", parser.isSet(demoSearchVideoOption));
    bool delayOk = false;
    const int searchDelay = parser.value(demoSearchDelayOption).toInt(&delayOk);
    setProperty("muzaiten.demoSearchDelayMs", delayOk ? searchDelay : 120);
    const QString demoArtist = parser.value(demoArtistOption).trimmed();
    setProperty("muzaiten.demoLibraryTrack", parser.value(demoLibraryTrackOption).trimmed());
    setProperty("muzaiten.demoQueueTrack", parser.value(demoQueueTrackOption).trimmed());
    setProperty("muzaiten.demoPlaylistName", parser.value(demoPlaylistNameOption).trimmed());
    setProperty("muzaiten.demoPlaylistTrack", parser.value(demoPlaylistTrackOption).trimmed());
    setProperty("muzaiten.demoFileExplorerLibraryPath", parser.value(demoFileExplorerLibraryPathOption).trimmed());
    setProperty("muzaiten.demoFileExplorerLibraryTrack", parser.value(demoFileExplorerLibraryTrackOption).trimmed());
    setProperty("muzaiten.demoFileExplorerSystemPath", parser.value(demoFileExplorerSystemPathOption).trimmed());
    setProperty("muzaiten.demoFileExplorerSystemTrack", parser.value(demoFileExplorerSystemTrackOption).trimmed());
    if (!demoArtist.isEmpty()) {
        setProperty("muzaiten.demoArtist", demoArtist);
    }
    const QString demoAlbum = parser.value(demoAlbumOption).trimmed();
    if (!demoAlbum.isEmpty()) {
        setProperty("muzaiten.demoAlbum", demoAlbum);
    }
    QStringList demoThemes = parseDemoThemes(parser.values(demoThemeOption));
    if (demoThemes.isEmpty()) {
        demoThemes = parseDemoThemes({qEnvironmentVariable("MUZAITEN_DEMO_THEMES")});
    }
    if (!demoThemes.isEmpty()) {
        setProperty("muzaiten.demoThemes", demoThemes);
    }
    setProperty("muzaiten.demoSize", parseDemoSize(parser.value(demoSizeOption)));
    const QString demoNowPlaying = parser.value(demoNowPlayingOption).trimmed();
    if (!demoNowPlaying.isEmpty()) {
        setProperty("muzaiten.demoNowPlaying", demoNowPlaying);
    }
    const QString demoNowPlayingState = parser.value(demoNowPlayingStateOption).trimmed().toLower();
    setProperty("muzaiten.demoNowPlayingState",
                demoNowPlayingState == QStringLiteral("playing") ? QStringLiteral("playing") : QStringLiteral("paused"));
    bool positionOk = false;
    const double nowPlayingPosition = parser.value(demoNowPlayingPositionOption).toDouble(&positionOk);
    setProperty("muzaiten.demoNowPlayingPosition", positionOk ? nowPlayingPosition : (2.0 / 3.0));
}

void MuzaitenApplication::configureLogging(bool verbose)
{
    if (verbose) {
        QLoggingCategory::setFilterRules(QStringLiteral("muzaiten.*.debug=true\nmuzaiten.*.info=true"));
    } else {
        QLoggingCategory::setFilterRules(QStringLiteral("muzaiten.*.debug=false\nmuzaiten.*.info=false"));
    }

    static auto *tagLibListener = new TagLibQtDebugListener(verbose);
    TagLib::setDebugListener(tagLibListener);
}
