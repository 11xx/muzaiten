#include "ui/RemoteRuntimeWindow.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QCloseEvent>
#include <QComboBox>
#include <QFont>
#include <QFontDatabase>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QScrollBar>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSlider>
#include <QStackedWidget>
#include <QStatusBar>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <utility>

namespace {

constexpr int kRowIndexRole = Qt::UserRole;
constexpr int kOccurrenceIdRole = Qt::UserRole + 1;
constexpr int kTrackPathRole = Qt::UserRole + 2;

QString connectionStateName(RuntimeIpcClient::State state)
{
    switch (state) {
    case RuntimeIpcClient::State::Disconnected:
        return QStringLiteral("disconnected");
    case RuntimeIpcClient::State::Connecting:
        return QStringLiteral("connecting");
    case RuntimeIpcClient::State::Handshaking:
        return QStringLiteral("handshaking");
    case RuntimeIpcClient::State::Ready:
        return QStringLiteral("ready");
    }
    return QStringLiteral("disconnected");
}

QString connectionStateLabel(RuntimeIpcClient::State state)
{
    switch (state) {
    case RuntimeIpcClient::State::Disconnected:
        return QStringLiteral("Disconnected");
    case RuntimeIpcClient::State::Connecting:
        return QStringLiteral("Connecting");
    case RuntimeIpcClient::State::Handshaking:
        return QStringLiteral("Handshaking");
    case RuntimeIpcClient::State::Ready:
        return QStringLiteral("Connected");
    }
    return QStringLiteral("Disconnected");
}

} // namespace

RemoteRuntimeWindow::RemoteRuntimeWindow(RuntimeIpcClient *client, QWidget *parent)
    : QMainWindow(parent)
    , m_client(client)
{
    setProperty("muzaiten.primaryWindow", true);
    setWindowTitle(QStringLiteral("muzaiten (Remote Runtime)"));
    resize(1120, 720);
    setMinimumSize(760, 480);

    buildUi();
    updateBannerLabel();
    updateSliceControls();
    updateTransportEnabled(false);

    auto *undoShortcut = new QShortcut(QKeySequence::Undo, this);
    connect(undoShortcut, &QShortcut::activated, this, &RemoteRuntimeWindow::undoQueue);
    auto *redoShortcut = new QShortcut(QKeySequence::Redo, this);
    connect(redoShortcut, &QShortcut::activated, this, &RemoteRuntimeWindow::redoQueue);
}

void RemoteRuntimeWindow::setCloseHandler(std::function<void()> handler)
{
    m_closeHandler = std::move(handler);
}

void RemoteRuntimeWindow::closeEvent(QCloseEvent *event)
{
    if (m_closeHandler) {
        event->ignore();
        m_closeHandler();
        return;
    }
    QMainWindow::closeEvent(event);
}

void RemoteRuntimeWindow::buildUi()
{
    auto *central = new QWidget(this);
    auto *root = new QVBoxLayout(central);
    root->setContentsMargins(8, 8, 8, 8);
    root->setSpacing(6);

    root->addWidget(buildBanner());
    root->addWidget(buildNavigation());

    m_pages = new QStackedWidget(central);
    m_pages->addWidget(buildQueuePage());
    m_pages->addWidget(buildSearchPage());
    m_pages->addWidget(buildDiagnosticsPage());
    root->addWidget(m_pages, 1);

    root->addWidget(buildTransportBar());

    setCentralWidget(central);
    statusBar()->showMessage(QStringLiteral("Connecting to standalone runtime..."));
    selectSection(Section::Queue);
}

QWidget *RemoteRuntimeWindow::buildBanner()
{
    auto *frame = new QFrame(this);
    frame->setFrameShape(QFrame::StyledPanel);
    auto *layout = new QHBoxLayout(frame);
    layout->setContentsMargins(8, 6, 8, 6);
    layout->setSpacing(8);

    m_connectionBadge = new QLabel(QStringLiteral("Disconnected"), frame);
    QFont badgeFont = m_connectionBadge->font();
    badgeFont.setBold(true);
    m_connectionBadge->setFont(badgeFont);
    layout->addWidget(m_connectionBadge);

    m_runtimeSummaryLabel = new QLabel(QStringLiteral("Waiting for runtime handshake"), frame);
    m_runtimeSummaryLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addWidget(m_runtimeSummaryLabel, 1);

    m_reconnectButton = new QPushButton(QStringLiteral("Reconnect"), frame);
    connect(m_reconnectButton, &QPushButton::clicked, this, &RemoteRuntimeWindow::reconnectRequested);
    layout->addWidget(m_reconnectButton);

    m_detachButton = new QPushButton(QStringLiteral("Detach and Quit"), frame);
    m_detachButton->setToolTip(QStringLiteral("Close this desktop client and leave the headless runtime running."));
    connect(m_detachButton, &QPushButton::clicked, this, &RemoteRuntimeWindow::detachAndQuitRequested);
    layout->addWidget(m_detachButton);

    m_stopRuntimeButton = new QPushButton(QStringLiteral("Stop Runtime and Quit"), frame);
    m_stopRuntimeButton->setToolTip(QStringLiteral("Cleanly shut down the attached headless runtime and quit."));
    connect(m_stopRuntimeButton, &QPushButton::clicked, this, &RemoteRuntimeWindow::stopRuntimeAndQuitRequested);
    layout->addWidget(m_stopRuntimeButton);

    return frame;
}

QWidget *RemoteRuntimeWindow::buildNavigation()
{
    auto *bar = new QWidget(this);
    auto *layout = new QHBoxLayout(bar);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(6);

    m_navQueueButton = new QPushButton(QStringLiteral("Queue"), bar);
    m_navQueueButton->setObjectName(QStringLiteral("navQueue"));
    m_navQueueButton->setCheckable(true);
    connect(m_navQueueButton, &QPushButton::clicked, this, [this] { selectSection(Section::Queue); });
    layout->addWidget(m_navQueueButton);

    m_navSearchButton = new QPushButton(QStringLiteral("Search"), bar);
    m_navSearchButton->setObjectName(QStringLiteral("navSearch"));
    m_navSearchButton->setCheckable(true);
    connect(m_navSearchButton, &QPushButton::clicked, this, [this] { selectSection(Section::Search); });
    layout->addWidget(m_navSearchButton);

    m_navDiagnosticsButton = new QPushButton(QStringLiteral("Runtime Diagnostics"), bar);
    m_navDiagnosticsButton->setObjectName(QStringLiteral("navDiagnostics"));
    m_navDiagnosticsButton->setCheckable(true);
    connect(m_navDiagnosticsButton, &QPushButton::clicked, this, [this] {
        selectSection(Section::Diagnostics);
        requestDiagnosticsRefresh();
    });
    layout->addWidget(m_navDiagnosticsButton);

    layout->addStretch(1);
    return bar;
}

QWidget *RemoteRuntimeWindow::buildQueuePage()
{
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(6);

    auto *toolbar = new QHBoxLayout();
    toolbar->setSpacing(6);

    m_sliceSummaryLabel = new QLabel(QStringLiteral("Queue empty"), page);
    toolbar->addWidget(m_sliceSummaryLabel, 1);

    m_prevPageButton = new QPushButton(QStringLiteral("Previous Page"), page);
    connect(m_prevPageButton, &QPushButton::clicked, this, [this] {
        m_sliceOffset = std::max(0, m_sliceOffset - m_pageSize);
        requestQueueRefresh(false);
    });
    toolbar->addWidget(m_prevPageButton);

    m_jumpCurrentButton = new QPushButton(QStringLiteral("Center Current"), page);
    connect(m_jumpCurrentButton, &QPushButton::clicked, this, [this] {
        requestQueueRefresh(true);
    });
    toolbar->addWidget(m_jumpCurrentButton);

    m_nextPageButton = new QPushButton(QStringLiteral("Next Page"), page);
    connect(m_nextPageButton, &QPushButton::clicked, this, [this] {
        if (m_hasMore) {
            m_sliceOffset += m_pageSize;
            requestQueueRefresh(false);
        }
    });
    toolbar->addWidget(m_nextPageButton);

    m_refreshQueueButton = new QPushButton(QStringLiteral("Refresh"), page);
    connect(m_refreshQueueButton, &QPushButton::clicked, this, [this] {
        requestQueueRefresh(false);
    });
    toolbar->addWidget(m_refreshQueueButton);

    m_removeSelectedButton = new QPushButton(QStringLiteral("Remove"), page);
    connect(m_removeSelectedButton, &QPushButton::clicked, this, &RemoteRuntimeWindow::removeSelectedQueueRows);
    toolbar->addWidget(m_removeSelectedButton);

    m_undoButton = new QPushButton(QStringLiteral("Undo"), page);
    m_undoButton->setToolTip(QStringLiteral("Undo last queue edit from this client (Ctrl+Z)."));
    connect(m_undoButton, &QPushButton::clicked, this, &RemoteRuntimeWindow::undoQueue);
    toolbar->addWidget(m_undoButton);

    m_redoButton = new QPushButton(QStringLiteral("Redo"), page);
    m_redoButton->setToolTip(QStringLiteral("Redo last undone queue edit from this client (Ctrl+Y)."));
    connect(m_redoButton, &QPushButton::clicked, this, &RemoteRuntimeWindow::redoQueue);
    toolbar->addWidget(m_redoButton);

    m_clearQueueButton = new QPushButton(QStringLiteral("Clear"), page);
    connect(m_clearQueueButton, &QPushButton::clicked, this, &RemoteRuntimeWindow::clearQueue);
    toolbar->addWidget(m_clearQueueButton);

    layout->addLayout(toolbar);

    m_queueTable = new QTableWidget(0, 5, page);
    m_queueTable->setHorizontalHeaderLabels({
        QStringLiteral("#"),
        QStringLiteral("Title"),
        QStringLiteral("Artist"),
        QStringLiteral("Album"),
        QStringLiteral("Duration"),
    });
    m_queueTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_queueTable->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_queueTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_queueTable->verticalHeader()->setVisible(false);
    m_queueTable->horizontalHeader()->setStretchLastSection(false);
    m_queueTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_queueTable->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_queueTable->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    m_queueTable->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Stretch);
    m_queueTable->horizontalHeader()->setSectionResizeMode(4, QHeaderView::ResizeToContents);
    connect(m_queueTable, &QTableWidget::cellDoubleClicked, this, [this](int row, int) {
        jumpToQueueRow(row);
    });
    connect(m_queueTable, &QTableWidget::cellActivated, this, [this](int row, int) {
        jumpToQueueRow(row);
    });

    auto *deleteShortcut = new QShortcut(QKeySequence::Delete, m_queueTable);
    deleteShortcut->setContext(Qt::WidgetShortcut);
    connect(deleteShortcut, &QShortcut::activated, this, &RemoteRuntimeWindow::removeSelectedQueueRows);

    connect(m_queueTable->verticalScrollBar(), &QScrollBar::valueChanged, this, [this](int value) {
        if (m_sliceRequestInFlight || !m_client || !m_client->isReady()) {
            return;
        }
        auto *bar = m_queueTable->verticalScrollBar();
        if (bar->maximum() <= 0) {
            return;
        }
        if (value == bar->maximum() && m_hasMore) {
            m_sliceOffset += m_pageSize;
            requestQueueRefresh(false);
        } else if (value == bar->minimum() && m_sliceOffset > 0) {
            m_sliceOffset = std::max(0, m_sliceOffset - m_pageSize);
            requestQueueRefresh(false);
        }
    });

    layout->addWidget(m_queueTable, 1);
    return page;
}

QWidget *RemoteRuntimeWindow::buildSearchPage()
{
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(6);

    auto *bar = new QHBoxLayout();
    bar->setSpacing(6);

    m_searchInput = new QLineEdit(page);
    m_searchInput->setPlaceholderText(QStringLiteral("Search library tracks over runtime IPC..."));
    connect(m_searchInput, &QLineEdit::returnPressed, this, &RemoteRuntimeWindow::runSearch);
    bar->addWidget(m_searchInput, 1);

    m_searchButton = new QPushButton(QStringLiteral("Search"), page);
    connect(m_searchButton, &QPushButton::clicked, this, &RemoteRuntimeWindow::runSearch);
    bar->addWidget(m_searchButton);

    m_searchEnqueueButton = new QPushButton(QStringLiteral("Enqueue Selected"), page);
    connect(m_searchEnqueueButton, &QPushButton::clicked, this, [this] { enqueueSelectedSearch(false); });
    bar->addWidget(m_searchEnqueueButton);

    m_searchPlayButton = new QPushButton(QStringLiteral("Play Selected"), page);
    connect(m_searchPlayButton, &QPushButton::clicked, this, [this] { enqueueSelectedSearch(true); });
    bar->addWidget(m_searchPlayButton);

    layout->addLayout(bar);

    m_searchStatusLabel = new QLabel(QStringLiteral("Enter a query to search the runtime library."), page);
    layout->addWidget(m_searchStatusLabel);

    m_searchTable = new QTableWidget(0, 4, page);
    m_searchTable->setHorizontalHeaderLabels({
        QStringLiteral("Title"),
        QStringLiteral("Artist"),
        QStringLiteral("Album"),
        QStringLiteral("Duration"),
    });
    m_searchTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_searchTable->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_searchTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_searchTable->verticalHeader()->setVisible(false);
    m_searchTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_searchTable->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_searchTable->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    m_searchTable->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    connect(m_searchTable, &QTableWidget::cellDoubleClicked, this, [this](int, int) {
        enqueueSelectedSearch(false);
    });
    connect(m_searchTable, &QTableWidget::cellActivated, this, [this](int, int) {
        enqueueSelectedSearch(false);
    });
    layout->addWidget(m_searchTable, 1);
    return page;
}

QWidget *RemoteRuntimeWindow::buildDiagnosticsPage()
{
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(6);

    auto *bar = new QHBoxLayout();
    auto *label = new QLabel(QStringLiteral("Runtime Info and IPC Diagnostics"), page);
    bar->addWidget(label, 1);

    m_refreshDiagButton = new QPushButton(QStringLiteral("Refresh Diagnostics"), page);
    connect(m_refreshDiagButton, &QPushButton::clicked, this, &RemoteRuntimeWindow::requestDiagnosticsRefresh);
    bar->addWidget(m_refreshDiagButton);
    layout->addLayout(bar);

    m_diagnosticsView = new QPlainTextEdit(page);
    m_diagnosticsView->setReadOnly(true);
    m_diagnosticsView->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    layout->addWidget(m_diagnosticsView, 1);
    return page;
}

QWidget *RemoteRuntimeWindow::buildTransportBar()
{
    auto *frame = new QFrame(this);
    frame->setFrameShape(QFrame::StyledPanel);
    auto *layout = new QVBoxLayout(frame);
    layout->setContentsMargins(8, 6, 8, 6);
    layout->setSpacing(6);

    auto *topRow = new QHBoxLayout();
    topRow->setSpacing(8);

    m_nowPlayingTitle = new QLabel(QStringLiteral("No track playing"), frame);
    QFont titleFont = m_nowPlayingTitle->font();
    titleFont.setBold(true);
    m_nowPlayingTitle->setFont(titleFont);
    topRow->addWidget(m_nowPlayingTitle, 1);

    m_nowPlayingMeta = new QLabel(QStringLiteral("Stopped"), frame);
    topRow->addWidget(m_nowPlayingMeta);
    layout->addLayout(topRow);

    auto *seekRow = new QHBoxLayout();
    seekRow->setSpacing(8);

    m_elapsedLabel = new QLabel(QStringLiteral("0:00"), frame);
    seekRow->addWidget(m_elapsedLabel);

    m_seekSlider = new QSlider(Qt::Horizontal, frame);
    m_seekSlider->setRange(0, 1000);
    connect(m_seekSlider, &QSlider::sliderPressed, this, [this] { m_seeking = true; });
    connect(m_seekSlider, &QSlider::sliderReleased, this, [this] {
        m_seeking = false;
        if (m_durationSec > 0.0) {
            const double targetMs = (static_cast<double>(m_seekSlider->value()) / 1000.0) * m_durationSec * 1000.0;
            sendTransport(QStringLiteral("seek"), {{QStringLiteral("ms"), std::max(0.0, targetMs)}});
        }
    });
    seekRow->addWidget(m_seekSlider, 1);

    m_durationLabel = new QLabel(QStringLiteral("0:00"), frame);
    seekRow->addWidget(m_durationLabel);
    layout->addLayout(seekRow);

    auto *controlsRow = new QHBoxLayout();
    controlsRow->setSpacing(6);

    m_prevTrackButton = new QPushButton(QStringLiteral("Previous"), frame);
    connect(m_prevTrackButton, &QPushButton::clicked, this, [this] { sendTransport(QStringLiteral("prev")); });
    controlsRow->addWidget(m_prevTrackButton);

    m_playPauseButton = new QPushButton(QStringLiteral("Play"), frame);
    connect(m_playPauseButton, &QPushButton::clicked, this, [this] { sendTransport(QStringLiteral("play-pause")); });
    controlsRow->addWidget(m_playPauseButton);

    m_nextTrackButton = new QPushButton(QStringLiteral("Next"), frame);
    connect(m_nextTrackButton, &QPushButton::clicked, this, [this] { sendTransport(QStringLiteral("next")); });
    controlsRow->addWidget(m_nextTrackButton);

    m_stopTrackButton = new QPushButton(QStringLiteral("Stop"), frame);
    connect(m_stopTrackButton, &QPushButton::clicked, this, [this] { sendTransport(QStringLiteral("stop")); });
    controlsRow->addWidget(m_stopTrackButton);

    controlsRow->addSpacing(12);

    controlsRow->addWidget(new QLabel(QStringLiteral("Volume:"), frame));
    m_volumeSlider = new QSlider(Qt::Horizontal, frame);
    m_volumeSlider->setRange(0, 100);
    m_volumeSlider->setValue(100);
    m_volumeSlider->setFixedWidth(120);
    connect(m_volumeSlider, &QSlider::valueChanged, this, [this](int value) {
        m_volumeLabel->setText(QStringLiteral("%1%").arg(value));
    });
    connect(m_volumeSlider, &QSlider::sliderReleased, this, [this] {
        sendTransport(QStringLiteral("volume"), {{QStringLiteral("percent"), m_volumeSlider->value()}});
    });
    controlsRow->addWidget(m_volumeSlider);

    m_volumeLabel = new QLabel(QStringLiteral("100%"), frame);
    m_volumeLabel->setFixedWidth(40);
    controlsRow->addWidget(m_volumeLabel);

    controlsRow->addSpacing(12);

    controlsRow->addWidget(new QLabel(QStringLiteral("Repeat:"), frame));
    m_repeatCombo = new QComboBox(frame);
    m_repeatCombo->addItem(QStringLiteral("Off"), QStringLiteral("off"));
    m_repeatCombo->addItem(QStringLiteral("One"), QStringLiteral("one"));
    m_repeatCombo->addItem(QStringLiteral("All"), QStringLiteral("all"));
    connect(m_repeatCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int idx) {
        if (idx < 0 || !m_client || !m_client->isReady()) return;
        const QString mode = m_repeatCombo->itemData(idx).toString();
        m_client->setRepeatMode(mode, [self = QPointer<RemoteRuntimeWindow>(this)](const QJsonObject &reply) {
            if (!self) return;
            if (reply.value(QStringLiteral("ok")).toBool()) {
                if (reply.contains(QStringLiteral("status"))) {
                    self->applyStatus(reply.value(QStringLiteral("status")).toObject());
                }
            } else {
                self->showNotice(reply.value(QStringLiteral("error")).toString(QStringLiteral("Failed to set repeat mode")));
            }
        });
    });
    controlsRow->addWidget(m_repeatCombo);

    controlsRow->addWidget(new QLabel(QStringLiteral("Shuffle:"), frame));
    m_shuffleCombo = new QComboBox(frame);
    m_shuffleCombo->addItem(QStringLiteral("Off"), QStringLiteral("off"));
    m_shuffleCombo->addItem(QStringLiteral("Queue"), QStringLiteral("queue"));
    m_shuffleCombo->addItem(QStringLiteral("Library"), QStringLiteral("library"));
    m_shuffleCombo->addItem(QStringLiteral("Radio"), QStringLiteral("radio"));
    connect(m_shuffleCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int idx) {
        if (idx < 0 || !m_client || !m_client->isReady()) return;
        const QString mode = m_shuffleCombo->itemData(idx).toString();
        m_client->setShuffleMode(mode, [self = QPointer<RemoteRuntimeWindow>(this)](const QJsonObject &reply) {
            if (!self) return;
            if (reply.value(QStringLiteral("ok")).toBool()) {
                if (reply.contains(QStringLiteral("status"))) {
                    self->applyStatus(reply.value(QStringLiteral("status")).toObject());
                }
            } else {
                self->showNotice(reply.value(QStringLiteral("error")).toString(QStringLiteral("Failed to set shuffle mode")));
            }
        });
    });
    controlsRow->addWidget(m_shuffleCombo);

    controlsRow->addStretch(1);
    layout->addLayout(controlsRow);

    return frame;
}

void RemoteRuntimeWindow::selectSection(Section section)
{
    m_section = section;
    m_pages->setCurrentIndex(static_cast<int>(section));
    m_navQueueButton->setChecked(section == Section::Queue);
    m_navSearchButton->setChecked(section == Section::Search);
    m_navDiagnosticsButton->setChecked(section == Section::Diagnostics);
}

void RemoteRuntimeWindow::applyConnectionState(RuntimeIpcClient::State state, const QString &detail)
{
    m_connectionState = state;
    m_connectionDetail = detail;
    const bool ready = state == RuntimeIpcClient::State::Ready;
    updateTransportEnabled(ready);
    updateBannerLabel();
    if (!detail.isEmpty()) {
        showNotice(detail);
    }
}

void RemoteRuntimeWindow::applyRuntimeInfo(const QJsonObject &info)
{
    m_runtimeInfo = info;
    if (info.contains(QStringLiteral("queue_total_count"))) {
        m_queueTotalCount = std::max(0, info.value(QStringLiteral("queue_total_count")).toInt(m_queueTotalCount));
    }
    updateBannerLabel();
    updateSliceControls();
    updateDiagnosticsView();
}

void RemoteRuntimeWindow::applyStatus(const QJsonObject &status)
{
    const QJsonObject playback = status.value(QStringLiteral("playback")).toObject();
    const QJsonObject track = status.value(QStringLiteral("track")).toObject();

    const QString state = playback.value(QStringLiteral("state")).toString(QStringLiteral("stopped")).toLower();
    m_playbackState = state;
    if (state == QLatin1String("playing")) {
        m_playPauseButton->setText(QStringLiteral("Pause"));
    } else {
        m_playPauseButton->setText(QStringLiteral("Play"));
    }

    const QString title = track.value(QStringLiteral("title")).toString();
    const QString artist = track.value(QStringLiteral("artist")).toString();
    const QString album = track.value(QStringLiteral("album")).toString();
    if (title.isEmpty() && artist.isEmpty()) {
        m_nowPlayingTitle->setText(QStringLiteral("No track playing"));
    } else if (artist.isEmpty()) {
        m_nowPlayingTitle->setText(title);
    } else {
        m_nowPlayingTitle->setText(QStringLiteral("%1: %2").arg(artist, title));
    }

    QString stateTitle = QStringLiteral("Stopped");
    if (state == QLatin1String("playing")) {
        stateTitle = QStringLiteral("Playing");
    } else if (state == QLatin1String("paused")) {
        stateTitle = QStringLiteral("Paused");
    }
    m_nowPlayingMeta->setText(album.isEmpty() ? stateTitle : QStringLiteral("%1 | %2").arg(album, stateTitle));

    m_durationSec = std::max(0.0, playback.value(QStringLiteral("duration")).toDouble(0.0));
    m_elapsedSec = std::clamp(playback.value(QStringLiteral("elapsed")).toDouble(0.0), 0.0,
                              std::max(0.0, m_durationSec));
    m_elapsedLabel->setText(formatDurationSeconds(m_elapsedSec));
    m_durationLabel->setText(formatDurationSeconds(m_durationSec));
    if (!m_seeking) {
        const QSignalBlocker block(m_seekSlider);
        const int pos = m_durationSec > 0.0
            ? static_cast<int>(std::lround((m_elapsedSec / m_durationSec) * 1000.0))
            : 0;
        m_seekSlider->setValue(std::clamp(pos, 0, 1000));
    }
    m_seekSlider->setEnabled(m_connectionState == RuntimeIpcClient::State::Ready
                             && playback.value(QStringLiteral("can_seek")).toBool(m_durationSec > 0.0));

    if (playback.contains(QStringLiteral("volume")) && !m_volumeSlider->isSliderDown()) {
        const int vol = std::clamp(playback.value(QStringLiteral("volume")).toInt(100), 0, 100);
        const QSignalBlocker block(m_volumeSlider);
        m_volumeSlider->setValue(vol);
        m_volumeLabel->setText(QStringLiteral("%1%").arg(vol));
    }

    if (playback.contains(QStringLiteral("repeat"))) {
        m_repeatMode = playback.value(QStringLiteral("repeat")).toString(QStringLiteral("off")).toLower();
        const int idx = m_repeatCombo->findData(m_repeatMode);
        if (idx >= 0) {
            const QSignalBlocker block(m_repeatCombo);
            m_repeatCombo->setCurrentIndex(idx);
        }
    }

    if (playback.contains(QStringLiteral("shuffle"))) {
        m_shuffleMode = playback.value(QStringLiteral("shuffle")).toString(QStringLiteral("off")).toLower();
        const int idx = m_shuffleCombo->findData(m_shuffleMode);
        if (idx >= 0) {
            const QSignalBlocker block(m_shuffleCombo);
            m_shuffleCombo->setCurrentIndex(idx);
        }
    }

    if (status.contains(QStringLiteral("queue_revision"))) {
        m_queueRevision = status.value(QStringLiteral("queue_revision")).toInteger(m_queueRevision);
        updateSliceControls();
    }
}

void RemoteRuntimeWindow::applyQueueSlice(const QJsonObject &reply)
{
    m_sliceRequestInFlight = false;
    m_queueLoaded = true;
    m_queueTotalCount = std::max(0, reply.value(QStringLiteral("total_count")).toInt(0));
    m_sliceOffset = std::max(0, reply.value(QStringLiteral("offset")).toInt(0));
    m_currentQueueIndex = reply.value(QStringLiteral("index")).toInt(-1);
    m_hasMore = reply.value(QStringLiteral("has_more")).toBool(false);
    m_queueRevision = reply.value(QStringLiteral("queue_revision"))
        .toInteger(reply.value(QStringLiteral("revision")).toInteger(m_queueRevision));

    if (m_client != nullptr) {
        m_client->setRebaseSlice(m_sliceOffset, m_pageSize, false);
    }

    const QJsonArray tracks = reply.value(QStringLiteral("tracks")).toArray();
    const QSignalBlocker block(m_queueTable);
    m_queueTable->setRowCount(static_cast<int>(tracks.size()));

    for (qsizetype i = 0; i < tracks.size(); ++i) {
        const QJsonObject track = tracks.at(i).toObject();
        const int row = static_cast<int>(i);
        const int queueIndex = track.value(QStringLiteral("index")).toInt(m_sliceOffset + row);
        const bool isCurrent = queueIndex == m_currentQueueIndex;
        const QString occurrenceId = track.value(QStringLiteral("occurrence_id")).toString();
        const QString title = track.value(QStringLiteral("title")).toString();
        const QString artist = track.value(QStringLiteral("artist")).toString();
        const QString album = track.value(QStringLiteral("album")).toString();
        const qint64 durationMs = track.value(QStringLiteral("duration_ms")).toInteger(0);

        auto *indexItem = new QTableWidgetItem(isCurrent
            ? QStringLiteral("> %1").arg(queueIndex + 1)
            : QString::number(queueIndex + 1));
        indexItem->setData(kRowIndexRole, queueIndex);
        indexItem->setData(kOccurrenceIdRole, occurrenceId);
        indexItem->setData(kTrackPathRole, track.value(QStringLiteral("path")).toString());

        auto *titleItem = new QTableWidgetItem(title);
        auto *artistItem = new QTableWidgetItem(artist);
        auto *albumItem = new QTableWidgetItem(album);
        auto *durItem = new QTableWidgetItem(formatDurationMs(durationMs));

        if (isCurrent) {
            QFont bold = indexItem->font();
            bold.setBold(true);
            indexItem->setFont(bold);
            titleItem->setFont(bold);
            artistItem->setFont(bold);
            albumItem->setFont(bold);
            durItem->setFont(bold);
        }

        m_queueTable->setItem(row, 0, indexItem);
        m_queueTable->setItem(row, 1, titleItem);
        m_queueTable->setItem(row, 2, artistItem);
        m_queueTable->setItem(row, 3, albumItem);
        m_queueTable->setItem(row, 4, durItem);
    }

    updateSliceControls();
}

void RemoteRuntimeWindow::applyDiagnostics(const QJsonObject &diagnostics)
{
    m_diagnostics = diagnostics;
    m_diagnosticsLoaded = true;
    m_diagnosticsFailed = false;
    updateDiagnosticsView();
}

void RemoteRuntimeWindow::showNotice(const QString &message, int timeoutMs)
{
    statusBar()->showMessage(message, timeoutMs);
}

void RemoteRuntimeWindow::updateBannerLabel()
{
    m_connectionBadge->setText(connectionStateLabel(m_connectionState));

    QStringList parts;
    const qint64 pid = m_runtimeInfo.value(QStringLiteral("pid")).toInteger(0);
    if (pid > 0) {
        parts.append(QStringLiteral("PID %1").arg(pid));
    }
    const quint64 inc = m_client ? m_client->incarnation() : 0;
    if (inc > 0) {
        parts.append(QStringLiteral("Incarnation %1").arg(inc));
    }
    const QString gen = m_client ? m_client->storeGeneration() : QString();
    if (!gen.isEmpty()) {
        parts.append(QStringLiteral("Gen %1").arg(gen));
    }
    if (m_client && !m_client->socketPath().isEmpty()) {
        parts.append(QStringLiteral("Socket %1").arg(m_client->socketPath()));
    }
    if (!m_connectionDetail.isEmpty() && m_connectionState != RuntimeIpcClient::State::Ready) {
        parts.append(m_connectionDetail);
    }
    m_runtimeSummaryLabel->setText(parts.isEmpty()
        ? QStringLiteral("Remote runtime client")
        : parts.join(QStringLiteral(" | ")));
}

void RemoteRuntimeWindow::updateSliceControls()
{
    const int shown = m_queueTable ? m_queueTable->rowCount() : 0;
    if (m_queueTotalCount <= 0) {
        m_sliceSummaryLabel->setText(QStringLiteral("Queue empty (rev %1)").arg(m_queueRevision));
    } else if (shown <= 0) {
        m_sliceSummaryLabel->setText(QStringLiteral("0 rows in slice of %1 total (rev %2)")
            .arg(m_queueTotalCount).arg(m_queueRevision));
    } else {
        m_sliceSummaryLabel->setText(QStringLiteral("Showing %1-%2 of %3 (rev %4)")
            .arg(m_sliceOffset + 1)
            .arg(m_sliceOffset + shown)
            .arg(m_queueTotalCount)
            .arg(m_queueRevision));
    }
    const bool ready = m_connectionState == RuntimeIpcClient::State::Ready;
    m_prevPageButton->setEnabled(ready && m_sliceOffset > 0);
    m_nextPageButton->setEnabled(ready && m_hasMore);
    m_jumpCurrentButton->setEnabled(ready && m_queueTotalCount > 0);
}

void RemoteRuntimeWindow::updateDiagnosticsView()
{
    if (!m_diagnosticsView) return;
    QJsonObject combined;
    if (!m_runtimeInfo.isEmpty()) {
        combined.insert(QStringLiteral("runtime_info"), m_runtimeInfo);
    }
    if (!m_diagnostics.isEmpty()) {
        combined.insert(QStringLiteral("ipc_diagnostics"), m_diagnostics);
    }
    if (m_client != nullptr) {
        combined.insert(QStringLiteral("client"), QJsonObject{
            {QStringLiteral("client_id"), m_client->clientId()},
            {QStringLiteral("actor_id"), m_client->actorId()},
            {QStringLiteral("state"), connectionStateName(m_connectionState)},
            {QStringLiteral("subscribed"), m_client->isSubscribed()},
            {QStringLiteral("last_seen_revision"), static_cast<qint64>(m_client->lastSeenRevision())},
            {QStringLiteral("last_acknowledged_revision"), static_cast<qint64>(m_client->lastAcknowledgedRevision())},
        });
    }
    m_diagnosticsView->setPlainText(QString::fromUtf8(QJsonDocument(combined).toJson(QJsonDocument::Indented)));
}

void RemoteRuntimeWindow::updateTransportEnabled(bool enabled)
{
    m_stopRuntimeButton->setEnabled(enabled);
    m_prevTrackButton->setEnabled(enabled);
    m_playPauseButton->setEnabled(enabled);
    m_nextTrackButton->setEnabled(enabled);
    m_stopTrackButton->setEnabled(enabled);
    m_seekSlider->setEnabled(enabled && m_durationSec > 0.0);
    m_volumeSlider->setEnabled(enabled);
    m_repeatCombo->setEnabled(enabled);
    m_shuffleCombo->setEnabled(enabled);
    m_refreshQueueButton->setEnabled(enabled);
    m_removeSelectedButton->setEnabled(enabled);
    m_undoButton->setEnabled(enabled);
    m_redoButton->setEnabled(enabled);
    m_clearQueueButton->setEnabled(enabled);
    m_searchButton->setEnabled(enabled);
    m_searchEnqueueButton->setEnabled(enabled);
    m_searchPlayButton->setEnabled(enabled);
    m_refreshDiagButton->setEnabled(enabled);
    updateSliceControls();
}

void RemoteRuntimeWindow::requestQueueRefresh(bool aroundCurrent)
{
    if (!m_client || !m_client->isReady()) {
        return;
    }
    m_sliceRequestInFlight = true;
    m_client->requestQueueSlice(m_sliceOffset, m_pageSize, aroundCurrent,
        [self = QPointer<RemoteRuntimeWindow>(this)](const QJsonObject &reply) {
            if (!self) return;
            self->m_sliceRequestInFlight = false;
            if (reply.value(QStringLiteral("ok")).toBool()) {
                self->applyQueueSlice(reply);
            } else {
                self->showNotice(reply.value(QStringLiteral("error")).toString(QStringLiteral("Queue slice request failed")));
            }
        });
}

void RemoteRuntimeWindow::requestDiagnosticsRefresh()
{
    if (!m_client || !m_client->isReady()) {
        return;
    }
    m_client->requestRuntimeInfo([self = QPointer<RemoteRuntimeWindow>(this)](const QJsonObject &reply) {
        if (!self) return;
        if (reply.value(QStringLiteral("ok")).toBool()) {
            self->applyRuntimeInfo(reply);
        }
    });
    m_client->requestDiagnostics([self = QPointer<RemoteRuntimeWindow>(this)](const QJsonObject &reply) {
        if (!self) return;
        if (reply.value(QStringLiteral("ok")).toBool()) {
            self->applyDiagnostics(reply);
        } else {
            self->m_diagnosticsFailed = true;
            self->showNotice(reply.value(QStringLiteral("error")).toString(QStringLiteral("Diagnostics request failed")));
        }
    });
}

void RemoteRuntimeWindow::sendTransport(const QString &command, const QJsonObject &args)
{
    if (!m_client || !m_client->isReady()) {
        return;
    }
    m_client->sendCommand(command, args, [self = QPointer<RemoteRuntimeWindow>(this), command](const QJsonObject &reply) {
        if (!self) return;
        if (reply.value(QStringLiteral("ok")).toBool()) {
            if (reply.contains(QStringLiteral("status")) && reply.value(QStringLiteral("status")).isObject()) {
                self->applyStatus(reply.value(QStringLiteral("status")).toObject());
            }
        } else {
            self->showNotice(QStringLiteral("%1 failed: %2")
                .arg(command, reply.value(QStringLiteral("error")).toString(QStringLiteral("unknown error"))));
        }
    });
}

void RemoteRuntimeWindow::jumpToQueueRow(int tableRow)
{
    if (!m_client || !m_client->isReady() || tableRow < 0 || tableRow >= m_queueTable->rowCount()) {
        return;
    }
    QTableWidgetItem *item = m_queueTable->item(tableRow, 0);
    if (!item) return;

    const QString occId = item->data(kOccurrenceIdRole).toString();
    QJsonObject args;
    if (!occId.isEmpty()) {
        args.insert(QStringLiteral("occurrence"), occId);
    } else {
        args.insert(QStringLiteral("index"), item->data(kRowIndexRole).toInt());
    }
    sendTransport(QStringLiteral("queue-jump"), args);
}

void RemoteRuntimeWindow::removeSelectedQueueRows()
{
    if (!m_client || !m_client->isReady()) {
        return;
    }
    const auto selected = m_queueTable->selectionModel()->selectedRows();
    if (selected.isEmpty()) {
        return;
    }
    QJsonArray occurrences;
    QJsonArray rows;
    bool allHaveOccurrences = true;
    for (const QModelIndex &idx : selected) {
        QTableWidgetItem *item = m_queueTable->item(idx.row(), 0);
        if (!item) continue;
        const QString occId = item->data(kOccurrenceIdRole).toString();
        if (occId.isEmpty()) {
            allHaveOccurrences = false;
        } else {
            occurrences.append(occId);
        }
        rows.append(item->data(kRowIndexRole).toInt());
    }
    if (rows.isEmpty()) return;

    QJsonObject args;
    if (allHaveOccurrences && !occurrences.isEmpty()) {
        args.insert(QStringLiteral("occurrences"), occurrences);
    } else {
        args.insert(QStringLiteral("rows"), rows);
    }
    m_client->sendCommand(QStringLiteral("queue-remove"), args,
        [self = QPointer<RemoteRuntimeWindow>(this)](const QJsonObject &reply) {
            if (!self) return;
            if (reply.value(QStringLiteral("ok")).toBool()) {
                if (reply.contains(QStringLiteral("status"))) {
                    self->applyStatus(reply.value(QStringLiteral("status")).toObject());
                }
                self->requestQueueRefresh(false);
            } else {
                self->showNotice(reply.value(QStringLiteral("error")).toString(QStringLiteral("Queue remove failed")));
            }
        });
}

void RemoteRuntimeWindow::undoQueue()
{
    if (!m_client || !m_client->isReady()) return;
    m_client->sendCommand(QStringLiteral("queue-undo"), {},
        [self = QPointer<RemoteRuntimeWindow>(this)](const QJsonObject &reply) {
            if (!self) return;
            if (reply.value(QStringLiteral("ok")).toBool()) {
                const bool applied = reply.value(QStringLiteral("applied")).toBool(false);
                self->showNotice(applied ? QStringLiteral("Queue undo applied.") : QStringLiteral("Nothing to undo."));
                if (reply.contains(QStringLiteral("status"))) {
                    self->applyStatus(reply.value(QStringLiteral("status")).toObject());
                }
                if (applied) self->requestQueueRefresh(false);
            } else {
                self->showNotice(reply.value(QStringLiteral("error")).toString(QStringLiteral("Queue undo failed")));
            }
        });
}

void RemoteRuntimeWindow::redoQueue()
{
    if (!m_client || !m_client->isReady()) return;
    m_client->sendCommand(QStringLiteral("queue-redo"), {},
        [self = QPointer<RemoteRuntimeWindow>(this)](const QJsonObject &reply) {
            if (!self) return;
            if (reply.value(QStringLiteral("ok")).toBool()) {
                const bool applied = reply.value(QStringLiteral("applied")).toBool(false);
                self->showNotice(applied ? QStringLiteral("Queue redo applied.") : QStringLiteral("Nothing to redo."));
                if (reply.contains(QStringLiteral("status"))) {
                    self->applyStatus(reply.value(QStringLiteral("status")).toObject());
                }
                if (applied) self->requestQueueRefresh(false);
            } else {
                self->showNotice(reply.value(QStringLiteral("error")).toString(QStringLiteral("Queue redo failed")));
            }
        });
}

void RemoteRuntimeWindow::clearQueue()
{
    if (!m_client || !m_client->isReady()) return;
    m_client->sendCommand(QStringLiteral("queue-clear"), {},
        [self = QPointer<RemoteRuntimeWindow>(this)](const QJsonObject &reply) {
            if (!self) return;
            if (reply.value(QStringLiteral("ok")).toBool()) {
                self->m_sliceOffset = 0;
                if (reply.contains(QStringLiteral("status"))) {
                    self->applyStatus(reply.value(QStringLiteral("status")).toObject());
                }
                self->requestQueueRefresh(false);
            } else {
                self->showNotice(reply.value(QStringLiteral("error")).toString(QStringLiteral("Queue clear failed")));
            }
        });
}

void RemoteRuntimeWindow::runSearch()
{
    if (!m_client || !m_client->isReady()) return;
    const QString query = m_searchInput->text().trimmed();
    if (query.isEmpty()) {
        m_searchStatusLabel->setText(QStringLiteral("Enter a non-empty search query."));
        return;
    }
    m_searchStatusLabel->setText(QStringLiteral("Searching..."));
    m_client->sendCommand(QStringLiteral("search"),
        {{QStringLiteral("query"), query}, {QStringLiteral("limit"), 100}},
        [self = QPointer<RemoteRuntimeWindow>(this)](const QJsonObject &reply) {
            if (!self) return;
            if (!reply.value(QStringLiteral("ok")).toBool()) {
                self->m_searchFailed = true;
                const QString err = reply.value(QStringLiteral("error")).toString(QStringLiteral("Search failed"));
                self->m_searchStatusLabel->setText(err);
                self->showNotice(err);
                return;
            }
            self->m_searchFailed = false;
            const QJsonArray results = reply.value(QStringLiteral("results")).toArray();
            self->m_searchTable->setRowCount(static_cast<int>(results.size()));
            for (qsizetype i = 0; i < results.size(); ++i) {
                const QJsonObject item = results.at(i).toObject();
                const int row = static_cast<int>(i);
                auto *titleItem = new QTableWidgetItem(item.value(QStringLiteral("title")).toString());
                titleItem->setData(kTrackPathRole, item.value(QStringLiteral("path")).toString());
                self->m_searchTable->setItem(row, 0, titleItem);
                self->m_searchTable->setItem(row, 1, new QTableWidgetItem(item.value(QStringLiteral("artist")).toString()));
                self->m_searchTable->setItem(row, 2, new QTableWidgetItem(item.value(QStringLiteral("album")).toString()));
                self->m_searchTable->setItem(row, 3, new QTableWidgetItem(
                    formatDurationMs(item.value(QStringLiteral("duration_ms")).toInteger(0))));
            }
            self->m_searchStatusLabel->setText(QStringLiteral("%1 search results").arg(results.size()));
        });
}

void RemoteRuntimeWindow::enqueueSelectedSearch(bool playNow)
{
    if (!m_client || !m_client->isReady()) return;
    const auto selected = m_searchTable->selectionModel()->selectedRows();
    if (selected.isEmpty()) return;

    QJsonArray paths;
    for (const QModelIndex &idx : selected) {
        QTableWidgetItem *item = m_searchTable->item(idx.row(), 0);
        if (!item) continue;
        const QString path = item->data(kTrackPathRole).toString();
        if (!path.isEmpty()) {
            paths.append(path);
        }
    }
    if (paths.isEmpty()) return;

    QJsonObject args{{QStringLiteral("paths"), paths}};
    if (playNow) {
        args.insert(QStringLiteral("play"), true);
    }
    m_client->sendCommand(QStringLiteral("enqueue"), args,
        [self = QPointer<RemoteRuntimeWindow>(this), count = paths.size(), playNow](const QJsonObject &reply) {
            if (!self) return;
            if (reply.value(QStringLiteral("ok")).toBool()) {
                self->showNotice(playNow
                    ? QStringLiteral("Playing %1 track(s).").arg(count)
                    : QStringLiteral("Enqueued %1 track(s).").arg(count));
                if (reply.contains(QStringLiteral("status"))) {
                    self->applyStatus(reply.value(QStringLiteral("status")).toObject());
                }
                self->requestQueueRefresh(false);
            } else {
                self->showNotice(reply.value(QStringLiteral("error")).toString(QStringLiteral("Enqueue failed")));
            }
        });
}

bool RemoteRuntimeWindow::navigateTarget(const QString &target)
{
    if (target == QLatin1String("queue")) {
        selectSection(Section::Queue);
        return true;
    }
    if (target == QLatin1String("search")) {
        selectSection(Section::Search);
        return true;
    }
    if (target == QLatin1String("diagnostics")) {
        selectSection(Section::Diagnostics);
        requestDiagnosticsRefresh();
        return true;
    }
    return false;
}

QJsonObject RemoteRuntimeWindow::uiState() const
{
    QString section = QStringLiteral("queue");
    if (m_section == Section::Search) {
        section = QStringLiteral("search");
    } else if (m_section == Section::Diagnostics) {
        section = QStringLiteral("diagnostics");
    }

    const bool connected = m_connectionState == RuntimeIpcClient::State::Ready;
    QJsonArray views;
    const auto addView = [&views](const QString &name, bool loaded, bool ready, bool failed) {
        views.append(QJsonObject{
            {QStringLiteral("target"), name},
            {QStringLiteral("loaded"), loaded},
            {QStringLiteral("ready"), ready && !failed},
            {QStringLiteral("failed"), failed},
        });
    };
    addView(QStringLiteral("queue"), m_queueLoaded, connected && m_queueLoaded, false);
    addView(QStringLiteral("search"), true, connected, m_searchFailed);
    addView(QStringLiteral("diagnostics"), m_diagnosticsLoaded, connected && m_diagnosticsLoaded, m_diagnosticsFailed);

    QJsonArray banners;
    if (!connected) {
        banners.append(QJsonObject{
            {QStringLiteral("code"), QStringLiteral("runtime-disconnected")},
            {QStringLiteral("state"), connectionStateName(m_connectionState)},
        });
    }

    return {
        {QStringLiteral("section"), section},
        {QStringLiteral("views"), views},
        {QStringLiteral("dialog"), QJsonValue(QJsonValue::Null)},
        {QStringLiteral("banners"), banners},
        {QStringLiteral("window_visible"), isVisible()},
        {QStringLiteral("offscreen"), qApp->platformName() == QLatin1String("offscreen")},
        {QStringLiteral("remote_runtime"), true},
        {QStringLiteral("connection_state"), connectionStateName(m_connectionState)},
        {QStringLiteral("runtime_pid"), m_runtimeInfo.value(QStringLiteral("pid")).toInteger(0)},
        {QStringLiteral("incarnation"), static_cast<qint64>(m_client ? m_client->incarnation() : 0)},
        {QStringLiteral("queue_total_count"), m_queueTotalCount},
        {QStringLiteral("queue_slice_offset"), m_sliceOffset},
        {QStringLiteral("queue_slice_count"), m_queueTable ? m_queueTable->rowCount() : 0},
        {QStringLiteral("queue_revision"), m_queueRevision},
        {QStringLiteral("playback_state"), m_playbackState},
        {QStringLiteral("repeat"), m_repeatMode},
        {QStringLiteral("shuffle"), m_shuffleMode},
    };
}

QString RemoteRuntimeWindow::formatDurationSeconds(double seconds)
{
    const qint64 total = std::max<qint64>(0, static_cast<qint64>(std::floor(seconds)));
    const qint64 mins = total / 60;
    const qint64 secs = total % 60;
    return QStringLiteral("%1:%2").arg(mins).arg(secs, 2, 10, QLatin1Char('0'));
}

QString RemoteRuntimeWindow::formatDurationMs(qint64 ms)
{
    return formatDurationSeconds(static_cast<double>(std::max<qint64>(0, ms)) / 1000.0);
}
