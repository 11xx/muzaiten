#pragma once

#include "runtime/RuntimeHost.h"
#include <QObject>
#include <QPointer>
#include <QStringList>
#include <optional>

class ArtworkCache;
class CoreClient;
class LibraryReader;
class LibraryWriter;
class MainWindow;
class QMenu;
class QSystemTrayIcon;
class QTimer;

class DesktopShell final : public QObject {
    Q_OBJECT
public:
    explicit DesktopShell(QObject *parent = nullptr);
    DesktopShell(RuntimeHost::Mode mode, RuntimeHost::BackendFactory factory = {}, QObject *parent = nullptr);
    ~DesktopShell() override;
    CoreClient *client() const { return m_client; }
    MainWindow *window() const;
    bool isDrained() const { return m_poolStopped; }
    void enableLegacyAdoption() { m_legacyAdoptionEnabled = true; }
    void start(const StoreGeneration &generation);
    void start(const StoreGeneration &generation, const muzaiten::domain::GenerationId &catalogue);
public slots:
    void showWindow();
    void releaseWindow();
    void quit();
signals:
    void ready();
    void legacyAdoptionRequested();
    void startupFailed(StartupStorage::Report report);
    void stopped(bool clean);
private:
    void initializeFrontend();
    void attachWindow();
    bool finishWindowChange();
    void releaseWindow(bool saveRuntimeState);
    void releaseWindowFromRuntime(quint64 showGeneration);
    void updateTray();
    void maybeStopped();
    RuntimeHost *m_runtime;
    CoreClient *m_client;
    LibraryReader *m_reader = nullptr;
    LibraryWriter *m_writer = nullptr;
    ArtworkCache *m_artwork = nullptr;
    QStringList m_storageWarnings;
    QString m_startupFailure;
    QPointer<MainWindow> m_window;
    QSystemTrayIcon *m_tray;
    QMenu *m_trayMenu;
    QTimer *m_releaseTimer;
    QTimer *m_shutdownTimer;
    QTimer *m_memoryTrimTimer;
    quint64 m_showGeneration = 0;
    bool m_started = false;
    bool m_showWhenReady = true;
    bool m_creatingWindow = false;
    bool m_windowAttached = false;
    std::optional<bool> m_releaseAfterCreate;
    bool m_quitAfterCreate = false;
    bool m_recoveryOffered = false;
    bool m_legacyAdoptionEnabled = false;
    bool m_quitting = false;
    bool m_runtimeStopped = false;
    bool m_readerStopped = false;
    bool m_writerStopped = false;
    bool m_artworkStopped = false;
    bool m_importDialogsStopped = false;
    bool m_poolStopping = false;
    bool m_poolStopped = false;
    bool m_clean = true;
    bool m_finished = false;
};
