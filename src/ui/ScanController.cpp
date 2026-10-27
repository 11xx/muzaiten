#include "ui/ScanController.h"
#include "ui/MainWindow.h"
#include "app/AppCore.h"
#include "runtime/CoreClient.h"
#include "runtime/ScanService.h"
#include "db/SettingsMirror.h"
#include "ui/PlaylistView.h"
#include "ui/SearchView.h"
#include <QProgressBar>
#include <QPushButton>
#include <QStatusBar>
#include <QTimer>

ScanController::ScanController(MainWindow &window)
    : QObject(&window), m_window(window), m_refresh(new QTimer(this))
{
    m_refresh->setSingleShot(true);
    m_refresh->setInterval(1500);
    connect(m_refresh, &QTimer::timeout, this, &ScanController::flushIncrementalRefresh);
    const auto setBusy = [this](bool busy) {
        m_window.m_scanProgress->setVisible(busy);
        m_window.m_stopScanButton->setVisible(busy);
        m_window.m_stopScanButton->setEnabled(busy);
    };
    connect(m_window.m_core, &CoreClient::scanBusyChanged, this, setBusy);
    setBusy(m_window.m_core->snapshot().scanBusy);
    connect(m_window.m_core, &CoreClient::scanProgress, this, [this](const ScanProgress &value) {
        if (value.background) {
            if (value.phase == QStringLiteral("filling") && value.total > 0) {
                m_window.statusBar()->showMessage(
                    QStringLiteral("Filling metadata: %1 tracks remaining").arg(value.remaining), 2000);
            }
            return;
        }
        if (value.phase == QStringLiteral("enumerating")) {
            m_window.statusBar()->showMessage(QStringLiteral("Scanning: enumerating files..."));
        } else if (value.total > 0) {
            m_window.statusBar()->showMessage(QStringLiteral("Scanning: re-read %1 of %2 changed (%3 found)")
                                                  .arg(value.processed).arg(value.total).arg(value.enumerated));
        } else {
            m_window.statusBar()->showMessage(QStringLiteral("Scanning: %1 files found").arg(value.enumerated));
        }
    });
    connect(m_window.m_core, &CoreClient::scanFinished, this, [this](const ScanOutcome &outcome) {
        flushIncrementalRefresh();
        // A canceled pass or a fill chunk that left work queued has not settled
        // the library; only a finished foreground pass or the drained backlog
        // rebuilds the search index.
        if (outcome.canceled || (outcome.background && !outcome.drained)) return;
        if (m_window.m_searchView) m_window.m_searchView->invalidateIndex(m_window.databasePath());
    });
    connect(m_window.m_core, &CoreClient::libraryChanged, this, &ScanController::scheduleIncrementalRefresh);
    connect(m_window.m_core, &CoreClient::playlistsChanged, this, [this] {
        if (m_window.m_playlistView) m_window.m_playlistView->reloadItems();
    });
}
void ScanController::startScan(const QString &root) { startScan(root, 0); }
void ScanController::startScan(const QString &root, int id)
{
    m_window.m_core->post([root, id](AppCore &core) { core.scanService()->startScan(root, id); });
}
void ScanController::scanEnabledSourceDirectories()
{
    m_window.m_core->post([](AppCore &core) { core.scanService()->scanEnabledSourceDirectories(); });
}
void ScanController::forceRescanEnabledSourceDirectories()
{
    m_window.m_core->post([](AppCore &core) { core.scanService()->scanEnabledSourceDirectories(true); });
}
void ScanController::scanSourceRoots(const QVector<ScanRoot> &roots)
{
    m_window.m_core->post([roots](AppCore &core) { core.scanService()->scanSourceRoots(roots); });
}
void ScanController::cancelScan()
{
    // The start command can still be in flight when the window asks to stop, so
    // the request is posted regardless of the last snapshot. Feedback follows
    // the button, which exists only once the scan is visible.
    if (m_window.m_core->snapshot().scanBusy) {
        m_window.m_stopScanButton->setEnabled(false);
        m_window.statusBar()->showMessage(QStringLiteral("Canceling scan..."), 5000);
    }
    m_window.m_core->post([](AppCore &core) { core.scanService()->cancel(); });
}
void ScanController::scheduleIncrementalRefresh() { if (!m_refresh->isActive()) m_refresh->start(); }
void ScanController::flushIncrementalRefresh()
{
    m_refresh->stop();
    m_window.refreshArtists();
    m_window.refreshLibraryFileExplorer();
}
int ScanController::scanProfileSetting() const
{
    const auto value = m_window.m_state->setting(QStringLiteral("scan.profile"), QStringLiteral("balanced"));
    return value == QStringLiteral("background") ? 0 : value == QStringLiteral("turbo") ? 2 : 1;
}
int ScanController::analysisPowerSetting() const
{
    const auto value = m_window.m_state->setting(QStringLiteral("analysis.power"), QStringLiteral("background"));
    return value == QStringLiteral("balanced") ? 1 : value == QStringLiteral("turbo") ? 2 : 0;
}
bool ScanController::guessedPlaceholdersEnabled() const
{
    return m_window.m_state->setting(QStringLiteral("scan.guessedPlaceholders"), QStringLiteral("1")) != QStringLiteral("0");
}
void ScanController::pumpMetadataFill() { m_window.m_core->post([](AppCore &core) { core.scanService()->pumpMetadataFill(); }); }
void ScanController::startMetadataFill(const QStringList &paths)
{
    m_window.m_core->post([paths](AppCore &core) { core.scanService()->startMetadataFill(paths); });
}
void ScanController::ensureDirectoryScanned(const QString &directory)
{
    m_window.m_core->post([directory](AppCore &core) { core.scanService()->ensureDirectoryScanned(directory); });
}
