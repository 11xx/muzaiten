#include "ui/DesktopShell.h"
#include "core/StartupTiming.h"
#include "core/ThreadJoin.h"
#include "core/AllocatorTuning.h"

#include "app/AppCore.h"
#include "db/SettingsMirror.h"
#include "runtime/CoreClient.h"
#include "runtime/LibraryReader.h"
#include "runtime/LibraryWriter.h"
#include "scanner/ArtworkCache.h"
#include "ui/MainWindow.h"
#include "ui/PlaylistImportDialog.h"
#include "ui/RecoveryFolderDialog.h"
#include "ui/StallProbe.h"

#include <QApplication>
#include <QIcon>
#include <QMenu>
#include <QScopedValueRollback>
#include <QStatusBar>
#include <QSystemTrayIcon>
#include <QTextStream>
#include <QThreadPool>
#include <QTimer>
#include <utility>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

DesktopShell::DesktopShell(QObject *parent)
    : DesktopShell(RuntimeHost::Mode::Threaded, {}, parent) {}

DesktopShell::DesktopShell(RuntimeHost::Mode mode, RuntimeHost::BackendFactory factory, QObject *parent)
    : QObject(parent), m_runtime(new RuntimeHost(mode, std::move(factory), this)),
      m_client(new CoreClient(*m_runtime, this)),
      m_tray(qApp->property("muzaiten.trayEnabled").toBool() ? new QSystemTrayIcon(this) : nullptr),
      m_trayMenu(m_tray ? new QMenu : nullptr), m_releaseTimer(new QTimer(this)), m_shutdownTimer(new QTimer(this)),
      m_memoryTrimTimer(new QTimer(this))
{
    qApp->setQuitOnLastWindowClosed(false);
#ifndef NDEBUG
    new StallProbe(this);
#endif
    if (m_tray) {
        m_tray->setIcon(qApp->windowIcon());
    m_tray->setToolTip(QStringLiteral("muzaiten"));
    m_trayMenu->addAction(QStringLiteral("Show muzaiten"), this, &DesktopShell::showWindow);
    for (auto *action : {
            m_trayMenu->addAction(QStringLiteral("Play / pause"), m_client->player(), &PlayerClient::togglePlayPause),
            m_trayMenu->addAction(QStringLiteral("Next"), m_client->player(), &PlayerClient::next),
            m_trayMenu->addAction(QStringLiteral("Previous"), m_client->player(), &PlayerClient::previous),
            m_trayMenu->addAction(QStringLiteral("Stop"), m_client->player(), &PlayerClient::stop),
        }) {
        action->setEnabled(false);
        connect(m_client, &CoreClient::ready, action, [action] { action->setEnabled(true); });
    }
    m_trayMenu->addSeparator();
    m_trayMenu->addAction(QStringLiteral("Quit"), this, &DesktopShell::quit);
    m_tray->setContextMenu(m_trayMenu);
    connect(m_tray, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason reason) {
        if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick) showWindow();
        else if (m_client->isReady() && reason == QSystemTrayIcon::MiddleClick) m_client->player()->togglePlayPause();
    });
    connect(m_client->player(), &PlayerClient::currentTrackChanged, this, [this](const Track &track, bool) {
        const QString title = track.title.isEmpty() ? track.filename : track.title;
        m_tray->setToolTip(track.path.isEmpty()
                               ? QStringLiteral("muzaiten")
                               : QStringLiteral("%1 - %2").arg(track.artistName, title));
    });
    connect(m_client->player(), &PlayerClient::playbackCleared, this, [this] {
        m_tray->setToolTip(QStringLiteral("muzaiten"));
    });
    }
    m_releaseTimer->setSingleShot(true);
    connect(m_releaseTimer, &QTimer::timeout, this, [this] { releaseWindow(); });
    m_shutdownTimer->setSingleShot(true);
    m_shutdownTimer->setInterval(8000);
    m_memoryTrimTimer->setInterval(120000);
    connect(m_memoryTrimTimer, &QTimer::timeout, this, [this] {
        if (m_quitting) return;
        if (m_reader) m_reader->releaseIdleMemory(/*dropBrowseIndex=*/false);
        if (m_writer) m_writer->releaseIdleMemory();
        if (m_artwork) m_artwork->releaseCacheMemory();
        m_client->post([](AppCore &core) { core.trimMemoryCaches(); });
        muzaiten::AllocatorTuning::reclaimUnusedMemory();
    });
    connect(m_shutdownTimer, &QTimer::timeout, this, [this] {
        m_clean = false;
        if (m_finished) return;
        m_finished = true;
        emit stopped(false);
    });
    connect(m_client, &CoreClient::ready, this, &DesktopShell::initializeFrontend);
    connect(m_runtime, &RuntimeHost::startupFailed, this, [this](const StartupStorage::Report &report) {
        m_startupFailure = report.summary();
        if (m_window) m_window->showStartupFailure(m_startupFailure);
        emit startupFailed(report);
    });
    connect(m_client, &CoreClient::showWindowRequested, this, &DesktopShell::showWindow);
    connect(m_client, &CoreClient::releaseWindowRequested, this, &DesktopShell::releaseWindowFromRuntime);
    connect(m_client, &CoreClient::quitRequested, this, &DesktopShell::quit);
    connect(m_runtime, &RuntimeHost::stopped, this, [this](bool clean) {
        m_runtimeStopped = m_runtime->isDrained();
        m_clean = m_clean && clean;
        maybeStopped();
    });
}
DesktopShell::~DesktopShell()
{
    delete m_window;
    if (m_artwork) { m_artwork->beginShutdown(); m_artwork->deleteLater(); }
    delete m_trayMenu;
}
MainWindow *DesktopShell::window() const { return m_window; }
void DesktopShell::start(const StoreGeneration &generation)
{
    m_started = true;
    if (m_showWhenReady) showWindow();
    m_runtime->start(generation);
}
void DesktopShell::start(const StoreGeneration &generation, const muzaiten::domain::GenerationId &catalogue)
{
    m_started = true;
    if (m_showWhenReady) showWindow();
    m_runtime->start(generation, catalogue);
}

void DesktopShell::initializeFrontend()
{
    if (m_quitting) return;
    const auto &environment = m_client->environment();
    StartupTiming::mark("frontend_start");
    const LibraryReader::Paths paths{environment.libraryPath, environment.playlistPath,
                                      environment.historyPath, environment.featuresPath,
                                      environment.selectedHistory, environment.scrobbleDelivery};
    m_reader = new LibraryReader(paths, environment.localCatalogue, this);
    m_reader->setServiceRouting(m_client->serviceRouting());
    connect(m_client, &CoreClient::serviceRoutingChanged, m_reader, &LibraryReader::setServiceRouting);
    m_writer = new LibraryWriter(paths, this);
    m_artwork = new ArtworkCache(environment.artworkPath);
    m_storageWarnings = environment.storageWarnings;
    connect(m_reader, &LibraryReader::stopped, this, [this] { m_readerStopped = true; maybeStopped(); });
    connect(m_writer, &LibraryWriter::stopped, this, [this] { m_writerStopped = true; maybeStopped(); });
    connect(m_artwork, &ArtworkCache::stopped, this, [this] { m_artworkStopped = true; m_artwork->deleteLater(); m_artwork = nullptr; maybeStopped(); });
    connect(m_artwork, &ArtworkCache::cacheUnavailable, this, [this](const QString &path, const QString &error) {
        const QString warning = QStringLiteral("Artwork cache unavailable: %1 (%2)").arg(error, path);
        m_storageWarnings.append(warning);
        QTextStream(stderr) << "storage warning: " << warning << '\n';
        if (m_window) m_window->statusBar()->showMessage(warning, 15000);
    });
    m_artwork->reportStatus();
    connect(environment.stateSettings.get(), &SettingsMirror::changed, this, [this](const QString &key) {
        if (key == QStringLiteral("tray.alwaysVisible")) updateTray();
    });
    StartupTiming::mark("frontend_services_ready");
    if (m_window && m_showWhenReady) {
        attachWindow();
        finishWindowChange();
    } else if (m_showWhenReady) {
        showWindow();
    }
    if (m_quitting) return;
    m_memoryTrimTimer->start();
    emit ready();
}
void DesktopShell::attachWindow()
{
    QScopedValueRollback<bool> creating(m_creatingWindow, true);
    const auto &environment = m_client->environment();
    m_window->attachRuntime(m_reader, m_writer, environment.stateSettings.get(),
                            environment.librarySettings.get(), m_artwork);
    m_windowAttached = true;
    if (m_legacyAdoptionEnabled) {
        m_window->setLegacyAdoptionHandler([this] {
            emit legacyAdoptionRequested();
            quit();
        });
    }
    if (!m_storageWarnings.isEmpty() && !m_client->snapshot().pendingDsdTakeover)
        m_window->statusBar()->showMessage(m_storageWarnings.join(QStringLiteral("; ")), 15000);
    ++m_showGeneration;
    m_client->post([](AppCore &core) {
        core.setFrontendAvailable(true);
        core.restoreInteractiveMemory();
    });
    if (!m_recoveryOffered && m_client->environment().localCatalogue && qApp->property("muzaiten.demoScreensDir").toString().isEmpty()) {
        m_recoveryOffered = true;
        RecoveryFolderDialog::offer(*m_client, m_window);
    }
    updateTray();
}

bool DesktopShell::finishWindowChange()
{
    if (std::exchange(m_quitAfterCreate, false)) {
        quit();
        return false;
    }
    if (const auto release = std::exchange(m_releaseAfterCreate, {})) {
        releaseWindow(*release);
        return false;
    }
    return true;
}

void DesktopShell::showWindow()
{
    m_showWhenReady = true;
    m_releaseAfterCreate.reset();
    if (m_quitting || m_creatingWindow) return;
    m_releaseTimer->stop();
    if (!m_window) {
        {
            QScopedValueRollback<bool> creating(m_creatingWindow, true);
            m_window = new MainWindow(m_client);
            StartupTiming::mark("window_constructed");
            m_window->setCloseHandler([this] {
                const bool trayAvailable = m_tray && (qApp->property("muzaiten.trayForced").toBool()
                    || QSystemTrayIcon::isSystemTrayAvailable());
                if (!m_started || trayAvailable) releaseWindow();
                else quit();
            });
            if (!m_startupFailure.isEmpty()) m_window->showStartupFailure(m_startupFailure);
        }
        if (!finishWindowChange()) return;
    }
    if (m_reader && !m_windowAttached) {
        attachWindow();
        if (!finishWindowChange()) return;
    } else if (m_windowAttached) {
        ++m_showGeneration;
        m_client->post([](AppCore &core) {
            core.setFrontendAvailable(true);
            core.restoreInteractiveMemory();
        });
    }
    if (m_window->isMinimized()) m_window->setWindowState(m_window->windowState() & ~Qt::WindowMinimized);
    StartupTiming::mark("show_start");
    m_window->show();
    StartupTiming::mark("show_done");
    if (m_quitting || !m_window) return;
    m_window->raise();
    m_window->activateWindow();
    if (m_quitting || !m_window) return;
    updateTray();
}
void DesktopShell::releaseWindow()
{
    releaseWindow(/*saveRuntimeState=*/true);
}
void DesktopShell::releaseWindowFromRuntime(quint64 showGeneration)
{
    // A runtime release carries the show generation it started from; a show
    // accepted since then owns the window it opened.
    if (showGeneration < m_showGeneration) return;
    releaseWindow(/*saveRuntimeState=*/false);
}
void DesktopShell::releaseWindow(bool saveRuntimeState)
{
    m_showWhenReady = false;
    if (m_creatingWindow) {
        m_releaseAfterCreate = saveRuntimeState;
        return;
    }
    if (!m_windowAttached && m_window && !m_quitting) {
        m_window->hide();
        updateTray();
        return;
    }
    const bool attached = std::exchange(m_windowAttached, false);
    if (m_window) {
        MainWindow *released = m_window;
        const quint64 releaseGeneration = m_showGeneration;
        released->persistViewState();
        released->hide();
        if (attached) connect(released, &QObject::destroyed, this, [this, releaseGeneration] {
            // The window's widget heap is freed before the runtime trims it.
            if (m_showGeneration != releaseGeneration) return;
            m_client->post([](AppCore &core) { core.releaseIdleMemory(); });
        }, Qt::SingleShotConnection);
        released->deleteLater();
        m_window = nullptr;
    }
    const auto &environment = m_client->environment();
    if (!m_reader) {
        updateTray();
        return;
    }
    if (environment.stateSettings) environment.stateSettings->flush(this);
    if (environment.librarySettings) environment.librarySettings->flush(this);
    if (environment.scrobbleSettings && environment.scrobbleSettings != environment.librarySettings)
        environment.scrobbleSettings->flush(this);
    if (attached) {
        m_client->post([saveRuntimeState](AppCore &core) {
            core.setFrontendAvailable(false);
            if (saveRuntimeState) core.saveWindowState();
        });
        if (m_artwork) m_artwork->releaseCacheMemory();
        if (m_reader) m_reader->releaseIdleMemory(/*dropBrowseIndex=*/true);
        if (m_writer) m_writer->releaseIdleMemory();
    }
    updateTray();
}
void DesktopShell::updateTray()
{
    if (!m_tray) return;
    const auto &state = m_client->environment().stateSettings;
    const bool always = state && state->setting(QStringLiteral("tray.alwaysVisible"), QStringLiteral("false")) == QStringLiteral("true");
    m_tray->setVisible(!m_quitting && (always || !m_window || !m_window->isVisible()));
}
void DesktopShell::quit()
{
    if (m_creatingWindow) {
        m_quitAfterCreate = true;
        return;
    }
    if (m_quitting) return;
    m_quitting = true;
    StartupTiming::mark("shutdown_requested");
    m_memoryTrimTimer->stop();
    m_releaseTimer->stop();
    releaseWindow();
    if (m_tray) m_tray->hide();
    m_shutdownTimer->start();
    if (m_reader) m_reader->stop(); else m_readerStopped = true;
    if (m_writer) m_writer->flush(this, [this](bool ok) { m_clean = m_clean && ok; m_writer->stop(); });
    else m_writerStopped = true;
    if (m_artwork) m_artwork->beginShutdown(); else m_artworkStopped = true;
    if (m_client->environment().localCatalogue) {
        m_importDialogsStopped = true;
    } else {
        PlaylistImportDialog::shutdownJobs(this, [this] {
            m_importDialogsStopped = true;
            maybeStopped();
        });
    }
    m_runtime->shutdown();
    maybeStopped();
}
void DesktopShell::maybeStopped()
{
    if (!m_quitting || m_finished || !m_runtimeStopped || !m_readerStopped || !m_writerStopped || !m_artworkStopped
        || !m_importDialogsStopped) return;
    if (m_poolStopping) return;
    m_poolStopping = true;
    // All global-pool work must finish before process-wide state is released.
    auto *join = QThread::create([] { QThreadPool::globalInstance()->waitForDone(); });
    connect(join, &QThread::finished, join, [join] { ThreadJoin::deleteWhenJoined(join); });
    connect(join, &QObject::destroyed, this, [this] {
        m_poolStopped = true;
        if (m_finished) return;
        m_finished = true;
        m_shutdownTimer->stop();
        emit stopped(m_clean);
    });
    join->start();
}
