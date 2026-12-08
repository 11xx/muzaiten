#pragma once

#include "ipc/RuntimeIpcClient.h"

#include <QJsonObject>
#include <QMainWindow>
#include <QString>

#include <functional>

class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QSlider;
class QStackedWidget;
class QTableWidget;

// Desktop window backed exclusively by RuntimeIpcClient over the runtime socket.
// Never opens SQLite databases or touches in-process AppCore / RuntimeHost state.
class RemoteRuntimeWindow final : public QMainWindow {
    Q_OBJECT

public:
    explicit RemoteRuntimeWindow(RuntimeIpcClient *client, QWidget *parent = nullptr);
    ~RemoteRuntimeWindow() override = default;

    void setCloseHandler(std::function<void()> handler);

    void applyConnectionState(RuntimeIpcClient::State state, const QString &detail = {});
    void applyRuntimeInfo(const QJsonObject &info);
    void applyStatus(const QJsonObject &status);
    void applyQueueSlice(const QJsonObject &reply);
    void applyDiagnostics(const QJsonObject &diagnostics);
    void showNotice(const QString &message, int timeoutMs = 5000);

    QJsonObject uiState() const;
    bool navigateTarget(const QString &target);

    int currentSliceOffset() const { return m_sliceOffset; }
    int slicePageSize() const { return m_pageSize; }
    bool isPlaying() const { return m_playbackState == QLatin1String("playing"); }

    void requestQueueRefresh(bool aroundCurrent = false);
    void requestDiagnosticsRefresh();

signals:
    void reconnectRequested();
    void detachAndQuitRequested();
    void stopRuntimeAndQuitRequested();

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    enum class Section {
        Queue = 0,
        Search = 1,
        Diagnostics = 2,
    };

    void buildUi();
    QWidget *buildBanner();
    QWidget *buildNavigation();
    QWidget *buildQueuePage();
    QWidget *buildSearchPage();
    QWidget *buildDiagnosticsPage();
    QWidget *buildTransportBar();

    void selectSection(Section section);
    void updateBannerLabel();
    void updateSliceControls();
    void updateDiagnosticsView();
    void updateTransportEnabled(bool enabled);

    void sendTransport(const QString &command, const QJsonObject &args = {});
    void jumpToQueueRow(int tableRow);
    void removeSelectedQueueRows();
    void undoQueue();
    void redoQueue();
    void clearQueue();
    void runSearch();
    void enqueueSelectedSearch(bool playNow);

    static QString formatDurationSeconds(double seconds);
    static QString formatDurationMs(qint64 ms);

    RuntimeIpcClient *m_client = nullptr;
    std::function<void()> m_closeHandler;

    RuntimeIpcClient::State m_connectionState = RuntimeIpcClient::State::Disconnected;
    QString m_connectionDetail;
    QJsonObject m_runtimeInfo;
    QJsonObject m_diagnostics;
    bool m_queueLoaded = false;
    bool m_diagnosticsLoaded = false;
    bool m_searchFailed = false;
    bool m_diagnosticsFailed = false;
    Section m_section = Section::Queue;

    // Banner widgets
    QLabel *m_connectionBadge = nullptr;
    QLabel *m_runtimeSummaryLabel = nullptr;
    QPushButton *m_reconnectButton = nullptr;
    QPushButton *m_detachButton = nullptr;
    QPushButton *m_stopRuntimeButton = nullptr;

    // Navigation widgets
    QPushButton *m_navQueueButton = nullptr;
    QPushButton *m_navSearchButton = nullptr;
    QPushButton *m_navDiagnosticsButton = nullptr;
    QStackedWidget *m_pages = nullptr;

    // Queue page widgets
    QLabel *m_sliceSummaryLabel = nullptr;
    QPushButton *m_prevPageButton = nullptr;
    QPushButton *m_jumpCurrentButton = nullptr;
    QPushButton *m_nextPageButton = nullptr;
    QPushButton *m_refreshQueueButton = nullptr;
    QPushButton *m_removeSelectedButton = nullptr;
    QPushButton *m_undoButton = nullptr;
    QPushButton *m_redoButton = nullptr;
    QPushButton *m_clearQueueButton = nullptr;
    QTableWidget *m_queueTable = nullptr;

    // Search page widgets
    QLineEdit *m_searchInput = nullptr;
    QPushButton *m_searchButton = nullptr;
    QPushButton *m_searchEnqueueButton = nullptr;
    QPushButton *m_searchPlayButton = nullptr;
    QLabel *m_searchStatusLabel = nullptr;
    QTableWidget *m_searchTable = nullptr;

    // Diagnostics page widgets
    QPushButton *m_refreshDiagButton = nullptr;
    QPlainTextEdit *m_diagnosticsView = nullptr;

    // Transport bar widgets
    QLabel *m_nowPlayingTitle = nullptr;
    QLabel *m_nowPlayingMeta = nullptr;
    QPushButton *m_prevTrackButton = nullptr;
    QPushButton *m_playPauseButton = nullptr;
    QPushButton *m_nextTrackButton = nullptr;
    QPushButton *m_stopTrackButton = nullptr;
    QLabel *m_elapsedLabel = nullptr;
    QSlider *m_seekSlider = nullptr;
    QLabel *m_durationLabel = nullptr;
    QSlider *m_volumeSlider = nullptr;
    QLabel *m_volumeLabel = nullptr;
    QComboBox *m_repeatCombo = nullptr;
    QComboBox *m_shuffleCombo = nullptr;

    // Cached runtime state
    QString m_playbackState = QStringLiteral("stopped");
    QString m_repeatMode = QStringLiteral("off");
    QString m_shuffleMode = QStringLiteral("off");
    double m_durationSec = 0.0;
    double m_elapsedSec = 0.0;
    bool m_seeking = false;

    int m_pageSize = 100;
    int m_sliceOffset = 0;
    int m_queueTotalCount = 0;
    int m_currentQueueIndex = -1;
    qint64 m_queueRevision = 0;
    bool m_hasMore = false;
    bool m_sliceRequestInFlight = false;
};
