#include "ui/MainWindow.h"
#include "core/StartupTiming.h"
#include "ui/RecoveryFolderDialog.h"

#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "runtime/LocalCatalogue.h"
#include "ui/ExtensionCoverRegistry.h"
#include "ui/ScrobbleCredentialsDialog.h"

#include "app/AppPaths.h"

#include <limits>

#include "app/AppCore.h"
#include "core/AllocatorTuning.h"
#include "core/MusicSort.h"
#include "core/MediaRef.h"
#include "core/Rating.h"
#include "core/TrackDisplay.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsMirror.h"
#include "runtime/ScanService.h"
#include "runtime/ImportService.h"
#include "runtime/PlaybackStateKeeper.h"
#include "runtime/RatingSyncService.h"
#include "runtime/AnalysisService.h"
#include "runtime/OutputController.h"
#include "runtime/QueueSession.h"
#include "ui/ExtensionsDialog.h"
#include "ui/ExtensionCatalogueView.h"
#include "ui/NavigationBar.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ServiceRouting.h"
#include "fs/LinkRoot.h"
#include "player/PlayerCore.h"
#include "playback/PlaybackBackend.h"
#include "playback/PlaybackProfileJson.h"
#include "mpd/MpdConfig.h"
#include "mpris/MprisService.h"
#include "scanner/ArtworkCache.h"
#include "ui/ArtworkImageQt.h"
#include "scanner/ArtworkSizing.h"
#include "ui/ArtworkCacheDialog.h"
#include "scanner/RatingTagSyncWorker.h"
#include "scrobble/LastFmCredentials.h"
#include "scrobble/LastFmScrobbler.h"
#include "scrobble/ListenBrainzHub.h"
#include "scrobble/ListenBrainzUrl.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ScrobbleBackfill.h"
#include "ui/AlbumGrid.h"
#include "ui/ArtistSidebar.h"
#include "ui/AudioAnalysisDialogs.h"
#include "ui/FileExplorerKeybindings.h"
#include "ui/FileExplorerView.h"
#include "ui/GenreCurationDialog.h"
#include "ui/KeybindCatalog.h"
#include "ui/KeybindingsDialog.h"
#include "ui/LinkRootsDialog.h"
#include "ui/ListeningHistoryPanel.h"
#include "ui/ScrobblersPanel.h"
#include "ui/ScrobblingDialog.h"
#include "ui/ScrobbleUploadDispatcher.h"
#include "ui/PlayerBar.h"
#include "ui/PanelBorderStyle.h"
#include "ui/PanelOrderDialog.h"
#include "ui/ReadFailureBanner.h"
#include "ui/PanelSearchController.h"
#include "ui/PlaybackProfileDialog.h"
#include "ui/PlaybackResumeDialog.h"
#include "ui/StopAfterDialog.h"
#include "ui/QueueKeybindings.h"
#include "ui/QueueScreen.h"
#include "ui/QueueTable.h"
#include "ui/QueueStore.h"
#include "ui/RankingDialog.h"
#include "ui/RightSidebar.h"
#include "ui/PlaylistAddDialog.h"
#include "ui/PlaylistImportDialog.h"
#include "ui/QueuePlaylistDiffDialog.h"
#include "ui/PlaylistView.h"
#include "ui/RadioCustomizationDialog.h"
#include "ui/TasteProfileDialog.h"
#include "ui/SearchView.h"
#include "ui/ScanController.h"
#include "ui/RatingSyncController.h"
#include "ui/ViewStatePersistence.h"
#include "ui/QueueSnapshotStore.h"
#include "ui/SemanticSearchDialog.h"
#include "ui/SourceDirectoriesDialog.h"
#include "ui/SplitterPersistence.h"
#include "ui/MainPanelKeybindings.h"
#include "ui/MusicExplorerView.h"
#include "ui/TableNavigationScroll.h"
#include "search/Exclusion.h"
#include "search/RankConfig.h"
#include "search/SearchIndex.h"
#include "ui/TrackPropertiesDialog.h"
#include "ui/TrackTable.h"
#include "ui/UiMetrics.h"

#include <QComboBox>
#include <QAction>
#include <QApplication>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QEvent>
#include <QStandardPaths>
#include <QFileInfo>
#include <QFileDialog>
#include <QCheckBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHash>
#include <QHBoxLayout>
#include <QDateTime>
#include <QImage>
#include <QInputDialog>
#include <QLabel>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QLineEdit>
#include <QListWidget>
#include <QLocale>
#include <QLoggingCategory>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QCloseEvent>
#include <QWindowStateChangeEvent>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QScopedValueRollback>
#include <QShortcut>
#include <QSet>
#include <QSpinBox>
#include <QSplitter>
#include <QStackedWidget>
#include <QJsonArray>
#include <QJsonObject>
#include <QStatusBar>
#include <QTimer>
#include <QToolButton>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QUrl>
#include <QVBoxLayout>
#include <QUuid>

#include <algorithm>
#include <cmath>

Q_LOGGING_CATEGORY(uiLog, "muzaiten.ui")

namespace {

quint64 nextSemanticStatusGeneration = 0;

// Album titles are joined into one key string (for persistence and change
// detection) and split back. Use the ASCII Unit Separator (0x1F), which cannot
// occur in a real tag value, so a title that itself contains a newline still
// round-trips to a single filter entry instead of several bogus ones.
constexpr char16_t kAlbumFilterSeparator = u'\x1F';
constexpr int kArtistSidebarMinimumWidth = 180;
constexpr int kCenterPaneMinimumWidth = 500;
constexpr int kRightSidebarMinimumWidth = 220;
constexpr int kPanelMinimumHeight = 140;
constexpr int kAutomaticSavedQueueLimit = 15;

QString mainArtistSidebarStyleSheet(const QWidget *widget)
{
    return panelBorderStyleSheet(QStringLiteral("ArtistSidebar#MainArtistSidebar"), panelTopBorder(), widget);
}

QString mainCenterFrameStyleSheet(const QWidget *widget)
{
    return panelBorderStyleSheet(QStringLiteral("QSplitter#MainCenterFrame"),
                                 panelTopBorder(),
                                 widget);
}

void setStyleSheetIfChanged(QWidget *widget, const QString &style, bool force = false)
{
    if (widget == nullptr) {
        return;
    }
    if (force && widget->styleSheet() == style) {
        widget->setStyleSheet(QString());
    }
    if (widget->styleSheet() != style) {
        widget->setStyleSheet(style);
    }
    if (force && widget->style() != nullptr) {
        widget->style()->unpolish(widget);
        widget->style()->polish(widget);
        widget->update();
    }
}

QString albumFilterKey(const QStringList &albumTitles)
{
    return albumTitles.join(QChar(kAlbumFilterSeparator));
}

QStringList normalizedAlbumTitles(QStringList albumTitles)
{
    albumTitles.removeAll(QString());
    albumTitles.removeDuplicates();
    return albumTitles;
}

QString newQueueIdentity()
{
    return QStringLiteral("queue:%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
}

qint64 queueSnapshotSavedAt(const QJsonObject &snapshot)
{
    qint64 savedAt = snapshot.value(QStringLiteral("savedAt")).toVariant().toLongLong();
    if (savedAt <= 0) {
        savedAt = static_cast<qint64>(snapshot.value(QStringLiteral("savedAt")).toDouble(0));
    }
    return savedAt;
}

QString queueSnapshotTimestamp(qint64 timestamp)
{
    if (timestamp <= 0) {
        return {};
    }
    return QDateTime::fromSecsSinceEpoch(timestamp).toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss"));
}

QString queueSnapshotLabel(const QJsonObject &snapshot, const QString &fallback)
{
    const QString name = snapshot.value(QStringLiteral("name")).toString().trimmed();
    if (!name.isEmpty()) {
        return name;
    }
    if (snapshot.value(QStringLiteral("source")).toString().trimmed() == QStringLiteral("radio")) {
        const QString timestamp = queueSnapshotTimestamp(queueSnapshotSavedAt(snapshot));
        if (!timestamp.isEmpty()) {
            return QStringLiteral("Radio session %1").arg(timestamp);
        }
        return QStringLiteral("Radio session");
    }
    return fallback;
}

bool queueSnapshotIsRadio(const QJsonObject &snapshot)
{
    return snapshot.value(QStringLiteral("source")).toString().trimmed() == QStringLiteral("radio");
}

QString defaultSavedQueueName(int ordinal)
{
    return QStringLiteral("saved queue %1").arg(std::max(1, ordinal));
}

QString queueSnapshotKey(const QJsonObject &snapshot)
{
    return QStringLiteral("%1|%2|%3")
        .arg(snapshot.value(QStringLiteral("id")).toString(),
             QString::number(queueSnapshotSavedAt(snapshot)),
             snapshot.value(QStringLiteral("name")).toString());
}

QJsonArray queueBacklogFromRoot(const QJsonObject &root)
{
    QJsonArray backlog;
    QSet<QString> seenIds;
    const auto appendSnapshot = [&backlog, &seenIds](const QJsonObject &snapshot) {
        if (snapshot.isEmpty() || queueSnapshotIsRadio(snapshot)) {
            return;
        }
        const QString id = snapshot.value(QStringLiteral("id")).toString();
        if (!id.isEmpty() && seenIds.contains(id)) {
            return;
        }
        backlog.append(snapshot);
        if (!id.isEmpty()) {
            seenIds.insert(id);
        }
    };

    appendSnapshot(root.value(QStringLiteral("previous")).toObject());
    for (const QJsonValue &value : root.value(QStringLiteral("backlog")).toArray()) {
        appendSnapshot(value.toObject());
    }
    return backlog;
}

QJsonArray radioQueueBacklogFromRoot(const QJsonObject &root)
{
    QJsonArray backlog;
    QSet<QString> seenIds;
    const auto appendSnapshot = [&backlog, &seenIds](QJsonObject snapshot, bool forceRadio) {
        if (snapshot.isEmpty()) {
            return;
        }
        if (forceRadio) {
            snapshot.insert(QStringLiteral("source"), QStringLiteral("radio"));
        } else if (!queueSnapshotIsRadio(snapshot)) {
            return;
        }
        const QString id = snapshot.value(QStringLiteral("id")).toString();
        if (!id.isEmpty() && seenIds.contains(id)) {
            return;
        }
        backlog.append(snapshot);
        if (!id.isEmpty()) {
            seenIds.insert(id);
        }
    };

    for (const QJsonValue &value : root.value(QStringLiteral("radioBacklog")).toArray()) {
        appendSnapshot(value.toObject(), true);
    }
    appendSnapshot(root.value(QStringLiteral("previous")).toObject(), false);
    for (const QJsonValue &value : root.value(QStringLiteral("backlog")).toArray()) {
        appendSnapshot(value.toObject(), false);
    }
    return backlog;
}

QVector<QJsonObject> automaticQueueSnapshotsFromRoot(const QJsonObject &root)
{
    QVector<QJsonObject> snapshots;
    for (const QJsonValue &value : queueBacklogFromRoot(root)) {
        const QJsonObject snapshot = value.toObject();
        if (!snapshot.isEmpty()) {
            snapshots.push_back(snapshot);
        }
    }
    for (const QJsonValue &value : radioQueueBacklogFromRoot(root)) {
        const QJsonObject snapshot = value.toObject();
        if (!snapshot.isEmpty()) {
            snapshots.push_back(snapshot);
        }
    }
    std::stable_sort(snapshots.begin(), snapshots.end(), [](const QJsonObject &left, const QJsonObject &right) {
        return queueSnapshotSavedAt(left) > queueSnapshotSavedAt(right);
    });
    return snapshots;
}

struct QueueSnapshotChoice {
    QJsonObject snapshot;
    QString key;
    QString name;
    QString meta;
};

QueueSnapshotChoice queueSnapshotChoice(const QJsonObject &snapshot, int ordinal)
{
    QueueSnapshotChoice choice;
    choice.snapshot = snapshot;
    choice.key = queueSnapshotKey(snapshot);
    choice.name = queueSnapshotLabel(snapshot, defaultSavedQueueName(ordinal));
    choice.meta = queueSnapshotTimestamp(queueSnapshotSavedAt(snapshot));
    return choice;
}

QVector<QueueSnapshotChoice> queueSnapshotChoicesFromRoot(const QJsonObject &root)
{
    QVector<QueueSnapshotChoice> choices;
    int ordinal = 1;
    for (const QJsonObject &snapshot : automaticQueueSnapshotsFromRoot(root)) {
        if (snapshot.isEmpty()) {
            continue;
        }
        choices.push_back(queueSnapshotChoice(snapshot, ordinal++));
    }
    for (const QJsonValue &value : root.value(QStringLiteral("saved")).toArray()) {
        const QJsonObject snapshot = value.toObject();
        if (snapshot.isEmpty()) {
            continue;
        }
        choices.push_back(queueSnapshotChoice(snapshot, ordinal++));
    }
    return choices;
}

QString nextSavedQueueName(const QJsonObject &root)
{
    QSet<QString> existing;
    for (const QueueSnapshotChoice &choice : queueSnapshotChoicesFromRoot(root)) {
        existing.insert(choice.name);
    }
    for (int i = 1; i <= 999; ++i) {
        const QString candidate = defaultSavedQueueName(i);
        if (!existing.contains(candidate)) {
            return candidate;
        }
    }
    return defaultSavedQueueName(static_cast<int>(existing.size()) + 1);
}

int chooseQueueSnapshot(QWidget *parent,
                        const QString &title,
                        const QString &prompt,
                        const QVector<QueueSnapshotChoice> &choices)
{
    QDialog dialog(parent);
    dialog.setWindowTitle(title);
    auto *layout = new QVBoxLayout(&dialog);
    auto *label = new QLabel(prompt, &dialog);
    layout->addWidget(label);

    auto *list = new QListWidget(&dialog);
    list->setSelectionMode(QAbstractItemView::SingleSelection);
    list->setWordWrap(true);
    for (int i = 0; i < choices.size(); ++i) {
        const QueueSnapshotChoice &choice = choices.at(i);
        auto *item = new QListWidgetItem(choice.meta.isEmpty()
                                             ? choice.name
                                             : QStringLiteral("%1\n%2").arg(choice.name, choice.meta),
                                         list);
        item->setData(Qt::UserRole, i);
        item->setSizeHint(QSize(360, choice.meta.isEmpty() ? 24 : 42));
    }
    if (list->count() > 0) {
        list->setCurrentRow(0);
    }
    layout->addWidget(list, 1);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    layout->addWidget(buttons);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QObject::connect(list, &QListWidget::itemDoubleClicked, &dialog, &QDialog::accept);
    dialog.resize(420, 320);
    if (dialog.exec() != QDialog::Accepted || list->currentItem() == nullptr) {
        return -1;
    }
    bool indexOk = false;
    const int index = list->currentItem()->data(Qt::UserRole).toInt(&indexOk);
    return indexOk ? index : -1;
}

QString cleanDirectoryPath(const QString &path)
{
    const QString cleaned = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
    if (cleaned.size() > 1 && cleaned.endsWith(QLatin1Char('/'))) {
        return cleaned.left(cleaned.size() - 1);
    }
    return cleaned;
}

// tracksForPaths keeps one entry per requested path, using an empty Track for a
// path the library no longer has. Queue operations skip those rows, so the
// start index has to be expressed in the surviving rows before it is applied.
QVector<Track> playableTracks(const QVector<Track> &tracks, int *startIndex = nullptr)
{
    QVector<Track> playable;
    playable.reserve(tracks.size());
    int mappedIndex = -1;
    for (int row = 0; row < tracks.size(); ++row) {
        if (tracks[row].path.isEmpty()) continue;
        if (startIndex != nullptr && row == *startIndex) mappedIndex = static_cast<int>(playable.size());
        playable.push_back(tracks[row]);
    }
    if (startIndex != nullptr) *startIndex = mappedIndex;
    return playable;
}

} // namespace

static PlaylistItem playlistItemFromTrack(const Track &track, const QString &query);

MainWindow::MainWindow(CoreClient *client, LibraryReader *reader, LibraryWriter *writer,
                       SettingsMirror *stateSettings, SettingsMirror *librarySettings, ArtworkCache *artwork,
                       QWidget *parent)
    : MainWindow(client, parent)
{
    attachRuntime(reader, writer, stateSettings, librarySettings, artwork);
}

MainWindow::MainWindow(CoreClient *client, QWidget *parent)
    : QMainWindow(parent), m_core(client), m_player(client->player()), m_playback(client->backend())
{
    setWindowTitle(QStringLiteral("muzaiten"));
    qRegisterMetaType<RatingTagSyncSummary>("RatingTagSyncSummary");
    resize(1440, 900);
    setMinimumSize(1100, 700);

    auto *central = new QWidget(this);
    auto *centralLayout = new QVBoxLayout(central);
    centralLayout->setContentsMargins(0, 0, 0, 0);
    centralLayout->setSpacing(0);

    m_playerBar = new PlayerBar(central);
    StartupTiming::mark("player_bar_constructed");
    centralLayout->addWidget(m_playerBar, 0);

    m_navBar = new NavigationBar(central);
    centralLayout->addWidget(m_navBar, 0);
    connect(m_navBar, &NavigationBar::sectionRequested, this, [this](NavigationBar::Section section) {
        switch (section) {
        case NavigationBar::Section::Library:
            switchMainView(m_mainView == MainView::LibraryMusicExplorer
                ? MainView::LibraryMusicExplorer : MainView::LibraryPanels);
            break;
        case NavigationBar::Section::Queue:
            switchMainView(MainView::Queue);
            break;
        case NavigationBar::Section::Playlists:
            switchMainView(MainView::Playlist);
            break;
        case NavigationBar::Section::Files:
            switchMainView(MainView::LibraryFileExplorer);
            break;
        case NavigationBar::Section::Search:
            switchMainView(MainView::Search);
            break;
        case NavigationBar::Section::Extensions:
            if (!m_extensionApprovalsSettled) {
                m_requestedView = MainView::ExtensionCatalogue;
                switchMainView(MainView::ExtensionCatalogue);
            } else {
                m_navBar->openDefaultExtension();
            }
            break;
        }
    });
    connect(m_playerBar, &PlayerBar::compactMenuChanged, this, &MainWindow::applyCompactMenu);
    connect(m_playerBar, &PlayerBar::aboutRequested, this, [this]() {
        QMessageBox::about(
            this, QStringLiteral("About muzaiten"),
            QStringLiteral("<b>muzaiten</b> %1<br/>"
                           "A local-first music player with an offline recommendation engine.<br/>"
                           "Released into the public domain under the Unlicense.")
                .arg(QCoreApplication::applicationVersion().toHtmlEscaped()));
    });
    m_mainStack = new QStackedWidget(central);
    centralLayout->addWidget(m_mainStack, 1);
    setCentralWidget(central);
    m_loadingPage = new QLabel(tr("Loading library…"), m_mainStack);
    m_loadingPage->setObjectName(QStringLiteral("StartupLoadingPage"));
    m_loadingPage->setAlignment(Qt::AlignCenter);
    m_mainStack->addWidget(m_loadingPage);
    m_playerBar->setStartupPending(true);

    // Connections owned by the loading page expire when the verified frontend attaches.
    const auto afterLoading = [this](QString label, std::function<void()> open) {
        m_loadingPage->setText(label);
        m_afterLoading = std::move(open);
    };
    connect(m_navBar, &NavigationBar::historyRequested, m_loadingPage, [this, afterLoading] {
        afterLoading(tr("Loading listening history…"), [this] { showListeningHistory(); });
    });
    connect(m_navBar, &NavigationBar::manageExtensionsRequested, m_loadingPage, [this, afterLoading](const QString &id) {
        m_navBar->setActiveSection(NavigationBar::Section::Extensions);
        afterLoading(tr("Loading extension catalogues…"), [this, id] { emit m_navBar->manageExtensionsRequested(id); });
    });
    m_navBar->setContextMenuPolicy(Qt::PreventContextMenu);
    connect(m_playerBar, &PlayerBar::keybindingsRequested, m_loadingPage, [this, afterLoading] {
        afterLoading(tr("Loading keybinds…"), [this] { configureKeybindings(); });
    });
    connect(m_playerBar, &PlayerBar::searchRankingRequested, m_loadingPage, [this, afterLoading] {
        afterLoading(tr("Loading search settings…"), [this] { configureSearchRanking(); });
    });
    connect(m_playerBar, &PlayerBar::queueViewRequested, this, [this] { switchMainView(MainView::Queue); });
    connect(m_playerBar, &PlayerBar::playlistViewRequested, this, [this] { switchMainView(MainView::Playlist); });
}

void MainWindow::attachRuntime(LibraryReader *reader, LibraryWriter *writer,
                               SettingsMirror *stateSettings, SettingsMirror *librarySettings, ArtworkCache *artwork)
{
    Q_ASSERT(m_loadingPage && reader && writer && stateSettings && librarySettings);
    delete std::exchange(m_loadingPage, nullptr);
    m_playerBar->setStartupPending(false);
    m_navBar->setContextMenuPolicy(Qt::CustomContextMenu);
    auto *central = centralWidget();
    auto *centralLayout = qobject_cast<QVBoxLayout *>(central->layout());
    m_libraryReader = reader;
    m_libraryWriter = writer;
    m_state = stateSettings;
    m_librarySettings = librarySettings;
    m_artworkCache = artwork;
    m_artistRequests = new QObject(this);
    m_albumRequests = new QObject(this);
    m_trackRequests = new QObject(this);
    m_directoryRequests = new QObject(this);
    m_libraryFilePlayRequests = new QObject(this);
    m_queueAnnotationRequests = new QObject(this);
    m_bulkAnnotationRequests = new QObject(this);
    m_viewStatePersistence = new ViewStatePersistence(*this);
    m_queueSnapshotStore = new QueueSnapshotStore(*m_core, *m_state, this);
    connect(m_navBar, &NavigationBar::historyRequested, this, &MainWindow::showListeningHistory);
    connect(m_navBar, &NavigationBar::extensionCatalogueRequested, this, &MainWindow::openCatalogue);
    connect(m_navBar, &NavigationBar::manageExtensionsRequested, this, [this](const QString &extId) {
        auto *dialog = new ExtensionsDialog(m_core, this, extId);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        connect(dialog, &ExtensionsDialog::openCatalogueRequested, this, &MainWindow::openCatalogue);
        dialog->open();
    });
    connect(m_navBar, &NavigationBar::customizeTabsRequested, this, &MainWindow::openCustomizeTabBarDialog);
    connect(m_navBar, &NavigationBar::hideTabBarRequested, this, [this] { applyTabBarVisible(false); });
    if (m_state) {
        const QString tabCfg = m_state->setting(QStringLiteral("ui.tabBarConfig"));
        if (!tabCfg.isEmpty()) m_navBar->applyTabConfigJson(tabCfg);
        const bool showTabBar = m_state->setting(QStringLiteral("ui.showTabBar"), QStringLiteral("true")) != QStringLiteral("false");
        m_navBar->setVisible(showTabBar);
        m_playerBar->setTabBarVisible(showTabBar);
    }

    m_queueStore = new QueueStore(this);

    m_rootSplitter = new QSplitter(Qt::Horizontal, m_mainStack);
    m_rootSplitter->setChildrenCollapsible(false);
    m_artistSidebar = new ArtistSidebar(m_rootSplitter);
    m_artistSidebar->setObjectName(QStringLiteral("MainArtistSidebar"));
    m_artistSidebar->setMinimumWidth(kArtistSidebarMinimumWidth);

    m_libraryCenterStack = new QStackedWidget(m_rootSplitter);
    m_libraryCenterStack->setMinimumWidth(kCenterPaneMinimumWidth);

    m_centerSplitter = new QSplitter(Qt::Vertical, m_libraryCenterStack);
    m_centerSplitter->setObjectName(QStringLiteral("MainCenterFrame"));
    m_centerSplitter->setChildrenCollapsible(false);
    m_centerSplitter->setMinimumWidth(kCenterPaneMinimumWidth);

    auto *albumPane = new QWidget(m_centerSplitter);
    albumPane->setMinimumHeight(kPanelMinimumHeight);
    auto *albumPaneLayout = new QVBoxLayout(albumPane);
    albumPaneLayout->setContentsMargins(0, 0, 0, 0);
    albumPaneLayout->setSpacing(0);
    m_albumFailureBanner = new ReadFailureBanner(albumPane);
    m_albumFailureBanner->setObjectName(QStringLiteral("AlbumReadFailureBanner"));
    connect(m_albumFailureBanner, &ReadFailureBanner::retryRequested, this, [this]() {
        refreshAlbumGrid(false);
    });
    albumPaneLayout->addWidget(m_albumFailureBanner);
    m_albumGrid = new AlbumGrid(albumPane);
    m_albumGrid->setObjectName(QStringLiteral("MainAlbumGrid"));
    albumPaneLayout->addWidget(m_albumGrid, 1);

    auto *trackPane = new QWidget(m_centerSplitter);
    trackPane->setMinimumHeight(kPanelMinimumHeight);
    auto *trackPaneLayout = new QVBoxLayout(trackPane);
    trackPaneLayout->setContentsMargins(0, 0, 0, 0);
    trackPaneLayout->setSpacing(0);
    m_trackFailureBanner = new ReadFailureBanner(trackPane);
    m_trackFailureBanner->setObjectName(QStringLiteral("TrackReadFailureBanner"));
    connect(m_trackFailureBanner, &ReadFailureBanner::retryRequested, this, &MainWindow::refreshTrackTable);
    trackPaneLayout->addWidget(m_trackFailureBanner);
    m_trackTable = new TrackTable(trackPane);
    m_trackTable->setServiceRouting(m_core->serviceRouting());
    trackPaneLayout->addWidget(m_trackTable, 1);
    m_trackTable->setTrackFlagResolver([this](const Track &track, const QString &flag) -> std::optional<bool> {
        if (track.localFile || track.localCatalogue) {
            return std::nullopt;
        }
        return cachedTrackFlag(track, flag);
    });
    m_centerSplitter->setStretchFactor(0, 55);
    m_centerSplitter->setStretchFactor(1, 45);
    m_centerSplitter->setSizes({540, 430});
    m_libraryCenterStack->addWidget(m_centerSplitter);

    m_rightSidebar = new RightSidebar(m_rootSplitter);
    m_rightSidebar->setObjectName(QStringLiteral("MainRightSidebar"));
    m_rightSidebar->setMinimumWidth(kRightSidebarMinimumWidth);
    m_rightSidebar->setQueueStore(m_queueStore);
    m_rightSidebar->setPickReasonResolver([this](const QString &path) {
        return m_pickReasons.value(path);
    });
    m_rightSidebar->setTrackFlagResolver([this](const Track &track, const QString &flag) {
        return cachedTrackFlag(track, flag);
    });

    m_rootSplitter->addWidget(m_artistSidebar);
    m_rootSplitter->addWidget(m_libraryCenterStack);
    m_rootSplitter->addWidget(m_rightSidebar);
    m_rootSplitter->setStretchFactor(0, 0);
    m_rootSplitter->setStretchFactor(1, 1);
    m_rootSplitter->setStretchFactor(2, 0);
    m_rootSplitter->setSizes({197, 1296, 298});
    restylePanelBorders();

    m_panelSearch = new PanelSearchController(central);

    m_mainStack->addWidget(m_rootSplitter);

    centralLayout->addWidget(m_panelSearch, 0);

    m_scanProgress = new QProgressBar(this);
    m_scanProgress->setRange(0, 0);
    m_scanProgress->setVisible(false);
    statusBar()->addPermanentWidget(m_scanProgress);
    m_radioProgress = new QProgressBar(this);
    m_radioProgress->setRange(0, 0);
    m_radioProgress->setMaximumWidth(110);
    m_radioProgress->setFormat(QStringLiteral("Loading radio"));
    m_radioProgress->setTextVisible(true);
    m_radioProgress->setVisible(false);
    statusBar()->addPermanentWidget(m_radioProgress);
    connect(m_core, &CoreClient::radioLoadingChanged, m_radioProgress, &QWidget::setVisible);
    m_radioProgress->setVisible(m_core->radioLoading());
    // Status-bar buttons act on click without taking keyboard focus from the
    // view; Tab still reaches them.
    m_stopScanButton = new QPushButton(QStringLiteral("Stop scan"), this);
    m_stopScanButton->setFocusPolicy(Qt::TabFocus);
    m_stopScanButton->setVisible(false);
    m_stopScanButton->setToolTip(QStringLiteral("Cancel the current library scan"));
    statusBar()->addPermanentWidget(m_stopScanButton);

    m_takeOverDeviceButton = new QPushButton(QStringLiteral("Take over device"), this);
    m_takeOverDeviceButton->setFocusPolicy(Qt::TabFocus);
    m_takeOverDeviceButton->setVisible(false);
    m_takeOverDeviceButton->setToolTip(
        QStringLiteral("Free the audio device from PipeWire and retry bit-perfect playback"));
    statusBar()->addPermanentWidget(m_takeOverDeviceButton);
    auto *stallStatus = new QLabel(this);
    statusBar()->addPermanentWidget(stallStatus);
    const auto showPlaybackStall = [this, stallStatus](const PlayerSnapshot &snapshot) {
        const auto &stall = snapshot.playbackStallReason;
        const QString display = !stall.isEmpty()
            ? stall
            : (!snapshot.playbackErrorMessage.isEmpty()
                   ? QStringLiteral("Playback error: %1").arg(snapshot.playbackErrorMessage)
                   : (!snapshot.playbackErrorCode.isEmpty()
                          ? QStringLiteral("Playback error: %1").arg(snapshot.playbackErrorCode)
                          : QString()));
        if (stallStatus->text() != display) stallStatus->setText(display);
        stallStatus->setVisible(!display.isEmpty());
        if (!snapshot.playbackErrorCode.isEmpty()
            && statusBar()->currentMessage().startsWith(QStringLiteral("Playback error:"))) {
            m_statusCode = snapshot.playbackErrorCode;
        }
        m_queueStore->setPlaybackStall(stall.isEmpty() ? QString{} : snapshot.currentTrack.queueOccurrenceId, stall);
    };
    connect(m_core, &CoreClient::snapshotChanged, this, showPlaybackStall);
    showPlaybackStall(m_core->snapshot());
    m_outputIndicator = new QLabel(this);
    m_outputIndicator->setVisible(false);
    statusBar()->addPermanentWidget(m_outputIndicator);

    connect(m_takeOverDeviceButton, &QPushButton::clicked, this, [this]() {
        if (m_dsdTakeoverPromptActive) {
            resolveDsdTakeoverPrompt(/*accepted=*/true);
        } else {
            attemptDeviceTakeover();
        }
    });
    m_scanController = new ScanController(*this);
    connect(m_core, &CoreClient::playbackIntentChanged, this, &MainWindow::cancelLibraryFilePlayback);
    connect(m_core, &CoreClient::scanFinished, this, [this](const ScanOutcome &outcome) {
        if (!m_libraryFilePlay || outcome.priorityRequest != m_libraryFilePlay->request) return;
        if (outcome.canceled) {
            refuseLibraryFilePlayback(QStringLiteral("The metadata read was canceled"));
        } else if (!outcome.error.isEmpty()) {
            refuseLibraryFilePlayback(outcome.error);
        } else {
            readLibraryFileForPlayback(true);
        }
    });
    m_ratingSyncController = new RatingSyncController(*this);
    connect(m_trackTable, &TrackTable::personalMenuRequested,
        m_ratingSyncController, &RatingSyncController::appendTrackPersonalMenu);
    connect(m_albumGrid, &AlbumGrid::releaseRatingMenuRequested,
        m_ratingSyncController, &RatingSyncController::appendReleaseRatingMenu);
    for (auto *table : m_rightSidebar->findChildren<QueueTable *>()) {
        table->setServiceRouting(m_core->serviceRouting());
        connect(table, &QueueTable::personalMenuRequested, m_ratingSyncController, &RatingSyncController::appendTrackPersonalMenu);
    }
    m_queueAutoplay = m_state->setting(QStringLiteral("queue.autoplay"), QStringLiteral("0")) == QStringLiteral("1");
    m_rightSidebar->setAutoplayEnabled(m_queueAutoplay);
    connect(m_rightSidebar, &RightSidebar::loadMoreRequested, this, &MainWindow::requestMoreQueueTracks);
    connect(m_rightSidebar, &RightSidebar::autoplayToggled, this, [this](bool enabled) {
        setQueueAutoplay(enabled, /*fromUi=*/true);
    });
    connect(m_rightSidebar, &RightSidebar::openExtensionAlbumRequested, this,
            [this](const Track &track) {
        openExtensionTrackDetail(track, ExtensionCatalogue::SubjectKind::Release);
    });
    connect(m_rightSidebar, &RightSidebar::openExtensionArtistRequested, this,
            [this](const Track &track) {
        openExtensionTrackDetail(track, ExtensionCatalogue::SubjectKind::Artist);
    });
    connect(m_core, &CoreClient::dynamicQueueStateChanged, this, [this](bool, bool) {
        updateQueueLoadMoreState();
    });
    connect(m_core, &CoreClient::queueAutoplayChanged, this, [this](bool enabled) {
        setQueueAutoplay(enabled, /*fromUi=*/false);
    });
    // Frontend snapshots and queued actions keep runtime objects out of views.
    connect(m_queueSnapshotStore, &QueueSnapshotStore::sourceChanged, this, &MainWindow::refreshQueueSourceDependentUi);
    connect(m_queueSnapshotStore, &QueueSnapshotStore::snapshotsChanged, this, &MainWindow::refreshSavedQueuePlaylistEntries);
    connect(m_queueSnapshotStore, &QueueSnapshotStore::playlistItemsChanged, this, [this]() {
        if (m_playlistView != nullptr) {
            m_playlistView->reloadPlaylists();
        }
    });
    connect(m_player, &PlayerClient::queueChanged, this, &MainWindow::syncQueueState);
    connect(m_player, &PlayerClient::queueReset, this, [this]() {
        if (!m_settingExtensionRadioQueue && m_activeExtensionRadio) {
            dismissActiveExtensionRadio();
        }
        m_autoplayLastSeedKey.clear();
        m_autoplayTopUpInFlight = false;
        syncQueueState();
    });
    connect(m_player, &PlayerClient::queueTracksChanged, this, &MainWindow::patchQueueRows);
    connect(m_player, &PlayerClient::currentIndexChanged, this, &MainWindow::onPlayerIndexChanged);
    connect(m_player, &PlayerClient::playNextRangeChanged, this, &MainWindow::refreshPlayNextRange);
    connect(m_player, &PlayerClient::currentTrackChanged, this, &MainWindow::presentTrack);
    connect(m_player, &PlayerClient::stopAfterChanged, this, [this]() {
        m_playerBar->setStopAfterStatus(m_player->stopAfterStatus());
    });
    connect(m_player, &PlayerClient::currentTrackUpdated, this, &MainWindow::presentCurrentTrackUpdate);
    connect(m_player, &PlayerClient::playbackCleared, this, &MainWindow::clearPresentedTrack);
    connect(m_player, &PlayerClient::volumeChanged, this, &MainWindow::applyPlayerVolume);
    // PlayerCore is the source of truth: reflect mode changes on the player bar.
    // AppCore handles MPRIS mirroring and state persistence independently.
    connect(m_player, &PlayerClient::repeatModeChanged, this, [this](RepeatMode mode) {
        m_playerBar->setRepeatMode(mode);
    });
    connect(m_player, &PlayerClient::shuffleModeChanged, this, [this](ShuffleMode mode) {
        m_playerBar->setShuffleMode(mode);
    });
    connect(m_player, &PlayerClient::radioActiveChanged, this, [this]() { syncRadioUiState(); });
    // Shuffle-percent persistence is handled by AppCore (state + MPRIS).
    connect(m_player, &PlayerClient::trackUnresolvable, this, [this](const Track &track) {
        if (m_libraryReader->readsLocalCatalogue()) {
            const auto title = track.title.isEmpty() ? track.path : track.title;
            statusBar()->showMessage(QStringLiteral("No playable source for %1").arg(title), 8000);
            return;
        }
        QMessageBox::warning(this, QStringLiteral("Playback"),
                             QStringLiteral("Could not resolve a readable file for %1").arg(track.path));
    });
    connect(m_player, &PlayerClient::dsdTakeoverRequested, this, &MainWindow::showDsdTakeoverPrompt);
    connect(statusBar(), &QStatusBar::messageChanged, this, [this] { m_statusCode.clear(); });
    connect(m_player, &PlayerClient::trackStartSkipped, this, [this](const Track &track, const QString &reason, const QString &code) {
        const QString title = track.title.isEmpty() ? track.filename : track.title;
        statusBar()->showMessage(reason.isEmpty()
                                     ? QStringLiteral("Skipped %1").arg(title)
                                     : QStringLiteral("Skipped %1: %2").arg(title, reason),
                                 8000);
        m_statusCode = code == QStringLiteral("rendition_unavailable") || code == QStringLiteral("unavailable")
            ? code : QStringLiteral("track_skipped");
    });
    m_rightSidebar->setLibraryReader(m_libraryReader);
    connect(m_artworkCache, &ArtworkCache::artworkReady, this, &MainWindow::onArtworkReady);
    connect(m_artworkCache, &ArtworkCache::artworkMissing, this, &MainWindow::onArtworkMissing);
    connect(m_artworkCache, &ArtworkCache::extensionRenditionReady, this, &MainWindow::sendServiceAlbumArt);
    connect(m_artworkCache, &ArtworkCache::extensionRenditionReady, this, &MainWindow::onExtensionThumbCacheReady);
    connect(m_core, &CoreClient::playbackArtworkChanged, this, &MainWindow::updateServiceAlbumArt);
    connect(m_core, &CoreClient::playbackArtworkReady, this, [this](ExtensionArtwork::PlaybackImage cover) {
        constexpr int side = static_cast<int>(ExtensionArtwork::playbackSize);
        if (cover.handle != m_serviceArtHandle || cover.handle != m_core->snapshot().playbackArtwork.handle
            || cover.rgba.size() != side * side * 4) return;
        const auto image = QImage(reinterpret_cast<const uchar *>(cover.rgba.constData()), side, side,
                                  QImage::Format_RGBA8888).copy();
        if (m_artworkCache && cover.admission) {
            m_artworkCache->storeExtensionRenditionRgba(*cover.admission, side, cover.rgba);
        }
        const Track cur = m_player->currentTrack();
        const auto routing = m_core->serviceRouting();
        const auto route = routing->routeTrack(cur);
        if (route.status == ServiceRouteResult::Status::Routed && route.extensionId == cover.extensionId
            && routing->artworkConnection(route) == cover.connectionId) {
            ExtensionCoverRegistry::instance().remember(cur.path, route.extensionId, cur.extensionArtworkRef,
                QPixmap::fromImage(image), cur.extensionAlbumKey, cover.connectionId);
        }
        applyCurrentArtwork(image);
    });
    connect(m_artworkCache, &ArtworkCache::usageChanged, this, [this](const ArtworkCacheUsage &usage) {
        m_artworkUsage = usage;
    });
    if (m_libraryReader->readsLocalCatalogue()) {
        constexpr int kIdleCatalogueRefreshMs = 120;
        constexpr int kScanCatalogueRefreshMs = 1500;
        m_catalogueRefresh = new QTimer(this);
        m_catalogueRefresh->setSingleShot(true);
        m_catalogueRefresh->setInterval(kIdleCatalogueRefreshMs);
        connect(m_catalogueRefresh, &QTimer::timeout, this, [this] {
            const bool scanning = m_core->snapshot().scanBusy;
            if (browsingLocalCatalogue()) refreshArtists();
            if (!scanning && m_searchView) {
                m_searchInvalidationDeferred = false;
                m_searchView->invalidateIndex(databasePath());
            } else if (scanning) {
                m_searchInvalidationDeferred = true;
            }
        });
        m_playlistRefresh = new QTimer(this);
        m_playlistRefresh->setSingleShot(true);
        m_playlistRefresh->setInterval(kIdleCatalogueRefreshMs);
        connect(m_playlistRefresh, &QTimer::timeout, this, [this] {
            if (m_playlistView) m_playlistView->reloadPlaylists();
        });
        connect(m_core, &CoreClient::localCatalogueChanged, this, [this] {
            m_ratingSyncController->presentTrack(m_player->currentTrack());
            const bool scanning = m_core->snapshot().scanBusy;
            if (scanning) {
                m_catalogueChangedWhileScanning = true;
                m_searchInvalidationDeferred = true;
                if (!m_catalogueRefresh->isActive()) {
                    m_catalogueRefresh->start(kScanCatalogueRefreshMs);
                }
                if (m_playlistView && !m_playlistRefresh->isActive()) {
                    m_playlistRefresh->start(kScanCatalogueRefreshMs);
                }
                return;
            }
            m_searchInvalidationDeferred = true;
            m_catalogueRefresh->start(kIdleCatalogueRefreshMs);
            if (m_playlistView) {
                m_playlistRefresh->start(kIdleCatalogueRefreshMs);
            }
            if (!browsingLocalCatalogue()) return;
            ++m_catalogueEpoch;
            for (auto *context : {m_artistRequests, m_albumRequests, m_trackRequests})
                m_libraryReader->supersede(context, ++m_readRevisions[context]);
            if (m_musicExplorerView)
                m_libraryReader->supersede(m_musicExplorerView, ++m_readRevisions[m_musicExplorerView]);
        });
        connect(m_core, &CoreClient::scanBusyChanged, this, [this](bool busy) {
            if (busy) return;
            m_catalogueRefresh->setInterval(kIdleCatalogueRefreshMs);
            m_playlistRefresh->setInterval(kIdleCatalogueRefreshMs);
            const bool hadChanges = std::exchange(m_catalogueChangedWhileScanning, false);
            const bool hadSearch = std::exchange(m_searchInvalidationDeferred, false);
            if (hadChanges) {
                m_catalogueRefresh->stop();
                if (browsingLocalCatalogue()) {
                    ++m_catalogueEpoch;
                    for (auto *context : {m_artistRequests, m_albumRequests, m_trackRequests})
                        m_libraryReader->supersede(context, ++m_readRevisions[context]);
                    if (m_musicExplorerView)
                        m_libraryReader->supersede(m_musicExplorerView, ++m_readRevisions[m_musicExplorerView]);
                    refreshArtists();
                }
                if (m_playlistView) {
                    m_playlistRefresh->stop();
                    m_playlistView->reloadPlaylists();
                }
            }
            if (hadSearch && m_searchView) {
                m_searchView->invalidateIndex(databasePath());
            }
        });
    }
    m_artworkBudgetTimer = new QTimer(this);
    m_artworkBudgetTimer->setSingleShot(true);
    m_artworkBudgetTimer->setInterval(1000);
    connect(m_artworkBudgetTimer, &QTimer::timeout, this, &MainWindow::pushArtworkBudgetInputs);

    connect(m_core, &CoreClient::notice, this, [this](const QString &message, int timeout) {
        statusBar()->showMessage(message, timeout);
    });
    connect(m_core, &CoreClient::lastFmAuthenticationUrlReady, this, [this](const QUrl &url) {
        QDesktopServices::openUrl(url);
        statusBar()->showMessage(QStringLiteral("Authorize muzaiten in your browser; it will connect automatically."), 15000);
    });
    connect(m_core, &CoreClient::lastFmAuthenticationSucceeded, this, [this](const QString &username) {
        statusBar()->showMessage(username.isEmpty() ? QStringLiteral("Last.fm authentication complete")
                                                    : QStringLiteral("Last.fm authenticated as %1").arg(username),
                                 8000);
    });
    connect(m_core, &CoreClient::lastFmAuthenticationFailed, this, [this](const QString &message) {
        statusBar()->showMessage(message, 10000);
    });
    connect(m_core, &CoreClient::backfillStatusChanged, this, &MainWindow::updateBackfillStatusDisplay);
    connect(m_core, &CoreClient::scrobbleBacklogProcessed, this,
            [this](const QString &destinationId, int sent, int skipped, int remaining) {
                const QString message = destinationId == ScrobbleDestinationConfig::lastFmId()
                    ? QStringLiteral("Last.fm processed %1 scrobbles (%2 skipped, %3 pending)")
                          .arg(sent).arg(skipped).arg(remaining)
                    : QStringLiteral("%1 processed %2 listens (%3 skipped, %4 pending)")
                          .arg(scrobbleDestinationName(destinationId)).arg(sent).arg(skipped).arg(remaining);
                statusBar()->showMessage(message, 6000);
                updateScrobbleBacklogActions();
            });
    connect(m_core, &CoreClient::scrobbleTokenValidated, this,
            [this](const QString &destinationId, quint64, const ScrobbleTestResult &result) {
                if (m_openScrobblersPanel != nullptr) {
                    return;
                }
                const QString name = scrobbleDestinationName(destinationId);
                QString message;
                switch (result.outcome) {
                case ScrobbleTestResult::Outcome::Accepted:
                    message = result.userName.isEmpty() ? QStringLiteral("%1 accepted its credential.").arg(name)
                        : QStringLiteral("%1 token valid: connected as %2").arg(name, result.userName);
                    break;
                case ScrobbleTestResult::Outcome::Rejected:
                    message = QStringLiteral("%1 token is invalid.").arg(name);
                    break;
                case ScrobbleTestResult::Outcome::StorageUnavailable:
                    message = QStringLiteral("%1 credential unavailable. Check the Scrobblers panel.").arg(name);
                    break;
                case ScrobbleTestResult::Outcome::Unanswered:
                    message = QStringLiteral("%1 did not answer, so its token was not checked. %2")
                                  .arg(name, result.error);
                    break;
                }
                statusBar()->showMessage(message, 8000);
            });
    connect(m_core, &CoreClient::scrobbleDestinationDisabled, this,
            [this](const QString &destinationId, const QString &message) {
                if (m_openScrobblersPanel != nullptr) {
                    m_openScrobblersPanel->adoptEnabledState(destinationId, false);
                }
                if (!message.isEmpty()) {
                    statusBar()->showMessage(message, 15000);
                    QMessageBox::warning(this, scrobbleDestinationName(destinationId), message);
                }
            });
    connect(m_core, &CoreClient::scrobbleSubmissionFailed, this, [this](const QString &, const QString &message) { statusBar()->showMessage(message, 10000); });
    connect(m_core, &CoreClient::scrobbleRemovalChanged, this, [this](const QString &, ScrobbleRemovalStatus status) {
        if (status.stage == ScrobbleRemovalStatus::Stage::Removed) updateScrobbleBacklogActions();
    });
    connect(m_core, &CoreClient::snapshotChanged, this, [this](const PlayerSnapshot &snapshot) {
        m_playbackProfile = snapshot.playbackProfile;
        m_playerBar->setVolumeControlEnabled(snapshot.playbackProfile.softwareVolume);
        m_playerBar->setAudioAnalysisRunStatus(snapshot.analysisRunning, AudioAnalysisData::progressLabel(m_audioAnalysisRunState));
        m_takeoverRequestId = snapshot.takeoverRequestId;
        m_dsdTakeoverPromptActive = snapshot.takeoverRequestId != 0;
        m_pendingDsdTakeoverName = snapshot.takeoverDeviceLabel;
        m_dsdTakeoverSecondsRemaining = snapshot.takeoverSecondsRemaining;
        m_takeOverDeviceButton->setVisible(snapshot.canTakeOverOutputDevice || m_dsdTakeoverPromptActive);
        updateDsdTakeoverPromptText();
        updateOutputIndicator();
    });
    connect(m_core, &CoreClient::importMpdProgress, this, [this](int imported, int total) {
        const auto message = total > 0 ? QStringLiteral("Importing MPD metadata: %1 / %2 tracks").arg(imported).arg(total)
                                       : QStringLiteral("Importing MPD metadata: %1 tracks").arg(imported);
        statusBar()->showMessage(message);
    });
    connect(m_core, &CoreClient::importMpdFinished, this, [this](int count, const QString &error, bool cancelled) {
        if (cancelled) {
            statusBar()->showMessage(QStringLiteral("MPD import cancelled"), 10000);
        } else if (!error.isEmpty()) {
            auto *warning = new QMessageBox(QMessageBox::Warning, QStringLiteral("MPD import"), error,
                QMessageBox::Ok, this);
            warning->setAttribute(Qt::WA_DeleteOnClose);
            warning->open();
        } else {
            statusBar()->showMessage(QStringLiteral("Imported %1 MPD tracks").arg(count), 10000);
        }
        loadExistingLibrary();
        if (m_searchView) m_searchView->invalidateIndex(databasePath());
    });
    if (!m_libraryReader->readsLocalCatalogue()) {
        connect(m_core, &CoreClient::importPlaylistsCreated, this, [this](const QVector<Playlist> &playlists) {
            for (const Playlist &playlist : playlists) m_dropImportPlaylists.insert(playlist.id);
            const bool selectFirst = m_dropImportSelectNext;
            m_dropImportSelectNext = false;
            if (m_playlistView) {
                m_playlistView->reloadPlaylists();
                m_playlistView->setImportingPlaylists(m_dropImportPlaylists);
                if (selectFirst && !playlists.isEmpty()) m_playlistView->selectPlaylist(playlists.first().id);
            }
        });
        connect(m_core, &CoreClient::importPlaylistItemsAppended, this, [this](qint64 id, const QVector<PlaylistItem> &items) {
            if (m_playlistView) m_playlistView->appendImportedItems(id, items);
            syncPlaylistBackedQueue(id);
        });
        connect(m_core, &CoreClient::importPlaylistFinished, this, &MainWindow::onDropImportPlaylistFinished);
        connect(m_core, &CoreClient::importDropFinished, this, &MainWindow::finishDropImport);
    }
    connect(m_core, &CoreClient::semanticStatusFinished, this, [this](quint64 generation, const QJsonObject &status, const QString &error) {
        finishSemanticStatusRequest(generation, m_semanticStatusForDownload, status, error);
    });
    connect(m_core, &CoreClient::semanticModelProgress, this, [this](const QJsonObject &event) {
        if (event.value(QStringLiteral("event")).toString() != QLatin1String("progress")) return;
        const double completed = event.value(QStringLiteral("completed")).toDouble();
        const double total = event.value(QStringLiteral("total")).toDouble();
        statusBar()->showMessage(total > 0
            ? QStringLiteral("Downloading semantic model… %1%").arg(completed * 100.0 / total, 0, 'f', 1)
            : QStringLiteral("Downloading semantic model…"));
    });
    connect(m_core, &CoreClient::semanticModelFinished, this, [this](const QString &error) {
        statusBar()->showMessage(error.isEmpty() ? QStringLiteral("Semantic model is ready")
            : QStringLiteral("Semantic model download failed: %1").arg(error), 8000);
    });
    connect(m_core, &CoreClient::analysisStatusChanged, this, [this](const AnalysisStatus &status) {
        m_audioAnalysisRunState.running = status.running;
        m_audioAnalysisRunState.power = status.power;
        m_audioAnalysisRunState.elapsedSecs = status.elapsedSecs;
        const bool labelSet = handleAudioAnalysisProgressLine(
            QString::fromUtf8(QJsonDocument(status.progress).toJson(QJsonDocument::Compact)));
        if (status.running && m_audioAnalysisRunState.phase == AudioAnalysisData::LiveStatus::Phase::Idle) {
            m_audioAnalysisRunState.phase = AudioAnalysisData::LiveStatus::Phase::AnalyzingFiles;
        }
        if (!labelSet) {
            m_playerBar->setAudioAnalysisRunStatus(status.running,
                status.running ? AudioAnalysisData::progressLabel(m_audioAnalysisRunState) : QString());
        }
    });
    connect(m_core, &CoreClient::analysisFinished, this, [this](const QJsonObject &result, const QString &error, bool canceled) {
        const bool restarting = m_audioAnalysisRestartPending;
        m_audioAnalysisRestartPending = false;
        m_audioAnalysisRunState = {};
        m_playerBar->setAudioAnalysisRunStatus(false, {});
        if (!error.isEmpty()) {
            const QString message = error.startsWith(QStringLiteral("Audio analysis"))
                ? error : QStringLiteral("Audio analysis failed: %1").arg(error);
            statusBar()->showMessage(message, 10000);
        } else if (canceled) {
            if (!restarting) {
                statusBar()->showMessage(
                    QStringLiteral("Audio analysis stopped: completed work is saved; run again to resume"), 8000);
            }
        } else {
            statusBar()->showMessage(AudioAnalysisData::finalSummary(
                result.value(QStringLiteral("scanned")).toInt(),
                result.value(QStringLiteral("skipped")).toInt(),
                result.value(QStringLiteral("failed")).toInt(),
                result.value(QStringLiteral("groups")).toInt(),
                result.value(QStringLiteral("elapsed_secs")).toDouble(),
                result.value(QStringLiteral("features_written")).toInt(-1)), 10000);
        }
    });
    connect(m_state, &SettingsMirror::writeFailed, this, [this](quint64, const QString &error) { showStorageError(error); });
    connect(m_librarySettings, &SettingsMirror::writeFailed, this, [this](quint64, const QString &error) { showStorageError(error); });
    connect(m_artistSidebar, &ArtistSidebar::artistSelected, this, &MainWindow::selectArtist);
    connect(m_artistSidebar, &ArtistSidebar::artistPlayRequested, this, &MainWindow::playArtistReplacingQueue);
    connect(m_artistSidebar, &ArtistSidebar::artistAddToQueueRequested, this, &MainWindow::addArtistToQueue);
    connect(m_artistSidebar, &ArtistSidebar::startArtistRadioRequested,
            this, &MainWindow::startArtistRadio);
    connect(m_artistSidebar, &ArtistSidebar::retryRequested, this, &MainWindow::refreshArtists);
    connect(m_artistSidebar, &ArtistSidebar::groupModeChanged, this, [this](BrowseGroupMode) {
        if (!browsingLocalCatalogue()) return;
        ++m_catalogueEpoch;
        clearPendingReveal();
        m_currentArtist.clear();
        m_selectedAlbumTitles.clear();
        m_selectedAlbumTitle.clear();
        m_loadedPanelArtist.clear();
        m_loadedPanelAlbumFilter.clear();
        refreshArtists();
    });
    connect(m_stopScanButton, &QPushButton::clicked, this, &MainWindow::cancelScan);
    connect(m_artistSidebar, &ArtistSidebar::librarySourceChanged, this, &MainWindow::onLibrarySourceChanged);
    connect(m_trackTable, &TrackTable::trackActivated, this, &MainWindow::appendAndPlayTrack);
    connect(m_trackTable, &TrackTable::playNextRequested, this, [this](const QVector<Track> &tracks) {
        enqueueTracksFromMenu(tracks, QueueAddMode::PlayNext, false);
    });
    connect(m_trackTable, &TrackTable::addToQueueRequested, this, [this](const QVector<Track> &tracks) {
        enqueueTracksFromMenu(tracks, QueueAddMode::Append, false);
    });
    connect(m_trackTable, &TrackTable::playNextTemporaryRequested, this, [this](const QVector<Track> &tracks) {
        enqueueTracksFromMenu(tracks, QueueAddMode::PlayNext, true);
    });
    connect(m_trackTable, &TrackTable::addToQueueTemporaryRequested, this, [this](const QVector<Track> &tracks) {
        enqueueTracksFromMenu(tracks, QueueAddMode::Append, true);
    });
    connect(m_trackTable, &TrackTable::trackRatingChanged, this, [this](const Track &track, int rating) {
        applyTrackRating(track, rating, QStringLiteral("track_table"));
    });
    connect(m_trackTable, &TrackTable::trackFlagChanged, this, &MainWindow::applyTrackFlag);
    connect(m_trackTable, &TrackTable::viewSettingsChanged, this, &MainWindow::saveTrackTableViewSettings);
    connect(m_albumGrid, &AlbumGrid::albumSelectionToggled, this, &MainWindow::selectAlbumFilter);
    connect(m_albumGrid, &AlbumGrid::albumSelectionCleared, this, &MainWindow::clearAlbumFilter);
    connect(m_albumGrid, &AlbumGrid::albumSelectionNarrowRequested, this, &MainWindow::narrowAlbumFilters);
    connect(m_albumGrid, &AlbumGrid::albumNarrowFollowRequested, this, &MainWindow::setAlbumNarrowFromGrid);
    connect(m_albumGrid, &AlbumGrid::albumPlayNextRequested, this, &MainWindow::playNextAlbum);
    connect(m_albumGrid, &AlbumGrid::albumPlayReplaceRequested, this, &MainWindow::playAlbumsReplacingQueue);
    connect(m_albumGrid, &AlbumGrid::albumAddToQueueRequested, this, &MainWindow::addAlbumToQueue);
    connect(m_albumGrid, &AlbumGrid::albumPlayNextTemporaryRequested, this, &MainWindow::playNextAlbumTemporary);
    connect(m_albumGrid, &AlbumGrid::albumAddToQueueTemporaryRequested, this, &MainWindow::addAlbumToQueueTemporary);
    connect(m_albumGrid, &AlbumGrid::albumStartRadioRequested, this, &MainWindow::startRadioFromAlbum);
    connect(m_albumGrid, &AlbumGrid::albumAddToPlaylistRequested, this, [this](const QStringList &titles) {
        readArtistTracks(m_currentArtist, titles, [this](QVector<Track> tracks) { openAddToPlaylistDialog(tracks); });
    });
    connect(m_albumGrid, &AlbumGrid::albumRatingChanged, this, &MainWindow::applyAlbumRating);
    connect(m_albumGrid, &AlbumGrid::viewSettingsChanged, this, &MainWindow::saveAlbumGridViewSettings);
    connect(m_artistSidebar, &ArtistSidebar::viewSettingsChanged, this, &MainWindow::saveArtistSidebarViewSettings);
    connect(m_rightSidebar, &RightSidebar::viewSettingsChanged, this, &MainWindow::saveRightSidebarViewSettings);
    connect(m_rightSidebar, &RightSidebar::annotationRetryRequested, this, [this]() {
        loadTrackAnnotations(m_core->snapshot().queue.tracks, m_queueAnnotationRequests);
    });
    m_panelSearch->registerTarget({
        MainPanelId::Queue,
        QStringLiteral("Queue"),
        m_rightSidebar->queueNavigationWidget(),
        [this]() { return m_rightSidebar->queueRowCount(); },
        [this]() { return m_rightSidebar->queueCurrentRow(); },
        [this](int row) { m_rightSidebar->setQueueCurrentRow(row); },
        [this](int row, int direction) { m_rightSidebar->setQueueCurrentRow(row, direction); },
        [this]() { m_rightSidebar->activateCurrentQueueTrack(); },
        {},
        {},
        {},
        {},
        {},
        {},
        {},
        {},
        {},
        {},
        [this]() { return m_rightSidebar->queueSearchDocuments(); },
        {},
        {},
        [this](int delta) { m_rightSidebar->moveQueueItems(delta); },
    });
    m_panelSearch->registerTarget({
        MainPanelId::Artists,
        QStringLiteral("Artists"),
        m_artistSidebar->navigationWidget(),
        [this]() { return m_artistSidebar->rowCount(); },
        [this]() { return m_artistSidebar->currentRow(); },
        [this](int row) { m_artistSidebar->setCurrentRow(row); },
        [this](int row, int direction) { m_artistSidebar->setCurrentRow(row, direction); },
        [this]() { m_artistSidebar->activateCurrentArtist(); },
        {},
        {},
        {},
        {},
        {},
        {},
        {},
        {},
        {},
        {},
        [this]() { return m_artistSidebar->searchDocuments(); },
    });
    m_panelSearch->registerTarget(libraryAlbumsPanelTarget());
    m_panelSearch->registerTarget(libraryTracksPanelTarget());
    connect(m_panelSearch, &PanelSearchController::statusMessage, this, [this](const QString &message, int timeoutMs) {
        statusBar()->showMessage(message, timeoutMs);
    });
    connect(m_panelSearch, &PanelSearchController::activePanelChanged, this, [this](MainPanelId) {
        saveMainWindowViewSettings();
    });
    connect(m_rootSplitter, &QSplitter::splitterMoved, this, [this]() {
        saveMainWindowViewSettings(/*captureSplitterSizes=*/true);
    });
    connect(m_centerSplitter, &QSplitter::splitterMoved, this, [this]() {
        saveMainWindowViewSettings(/*captureSplitterSizes=*/true);
    });
    connect(m_rightSidebar, &RightSidebar::queueCommandRequested, this, [this](CoreCommand command) { m_core->post(std::move(command)); });
    connect(m_rightSidebar, &RightSidebar::queueTrackActivated, this, [this](int index) {
        playQueueIndex(index, /*notifyScrobbler=*/true, /*startPaused=*/false, /*explicitJump=*/true);
    });
    connect(m_rightSidebar, &RightSidebar::queueTrackRatingChanged, this, [this](const Track &track, int rating) {
        applyTrackRating(track, rating, QStringLiteral("right_sidebar"));
    });
    connect(m_rightSidebar, &RightSidebar::queueRowsMoveRequested, this, &MainWindow::moveQueueRows);
    connect(m_rightSidebar, &RightSidebar::queueRowsRemoveRequested, this, &MainWindow::removeQueueRows);
    connect(m_rightSidebar, &RightSidebar::removeAllMissingTracksRequested, this, &MainWindow::removeMissingTracks);
    connect(m_rightSidebar, &RightSidebar::queueClearRequested, this, &MainWindow::clearQueue);
    connect(m_rightSidebar, &RightSidebar::clearPlayNextPriorityRequested, this, &MainWindow::clearPlayNextPriority);
    connect(m_rightSidebar, &RightSidebar::refreshRadioPicksBelowRequested,
            this, [this](int row) { CoreCommand command; command.kind = CoreCommand::Kind::RefreshRadioPicks; command.row = m_queueStore->rowRef(row); m_core->post(command); });
    // MPRIS transport, IPC, and tray are handled by AppCore.
    const auto refreshExtensions = [this] {
        const auto generation = ++m_extensionsGeneration;
        m_core->queryValue(this, [](AppCore &core) {
            auto *host = core.extensionHost();
            return std::pair{host->extensions(), host->serviceRouting()->checkingFingerprints()};
        }, [this, generation](Async::Result<std::pair<QVector<ExtensionStatus>, bool>> result) {
                if (result.ok() && generation == m_extensionsGeneration) {
                    auto &[extensions, checkingApprovals] = *result.value;
                    m_extensions = std::move(extensions);
                    m_playerBar->setExtensions(m_extensions);
                    m_extensionApprovalsSettled = !checkingApprovals;
                    if (m_extensionApprovalsSettled) m_navBar->setExtensions(m_extensions);
                    if (m_catalogueView) m_catalogueView->setExtensions(m_extensions);
                    refreshExtensionQueueCapabilities();
                    if (!checkingApprovals && m_requestedView == MainView::ExtensionCatalogue) {
                        m_requestedView.reset();
                        m_navBar->openDefaultExtension();
                    }
                }
            });
    };
    connect(m_playerBar, &PlayerBar::extensionsMenuAboutToShow, this, refreshExtensions);
    connect(m_core, &CoreClient::extensionsChanged, this, refreshExtensions);
    connect(m_core, &CoreClient::serviceRoutingChanged, this, [this](std::shared_ptr<const ServiceRoutingTable> routing) {
        if (m_activeExtensionRadio && !m_activeExtensionRadio->accountPin.isEmpty()) {
            const auto extension = routing->extension(m_activeExtensionRadio->extensionId);
            if (!extension || extension->activeConnectionId != m_activeExtensionRadio->accountPin)
                dismissActiveExtensionRadio();
        }
        for (auto *table : findChildren<QueueTable *>()) table->setServiceRouting(routing);
        if (m_trackTable) m_trackTable->setServiceRouting(routing);
        if (m_libraryReader) m_libraryReader->setServiceRouting(std::move(routing));
        if (m_playlistView) m_playlistView->reloadPlaylists();
        refreshSavedQueuePlaylistEntries();
    });
    connect(m_playerBar, &PlayerBar::extensionDestinationRequested, this, &MainWindow::openCatalogue);
    connect(m_playerBar, &PlayerBar::manageExtensionsRequested, this, [this] {
        auto *dialog = new ExtensionsDialog(m_core, this);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        connect(dialog, &ExtensionsDialog::openCatalogueRequested, this, &MainWindow::openCatalogue);
        dialog->open();
    });
    connect(m_playerBar, &PlayerBar::extensionActionRequested, this, [this](const QString &id, const ExtensionAction &action) {
        QJsonObject input;
        if (action.input == QStringLiteral("text")) {
            bool accepted = false;
            const QString text = QInputDialog::getText(this, action.label, QStringLiteral("Text:"), QLineEdit::Normal, {}, &accepted);
            if (!accepted) return;
            input.insert(QStringLiteral("text"), text);
        }
        m_core->query(this, [id, actionId = action.id, input](AppCore &core) {
            return core.extensionHost()->handleIpc(QStringLiteral("extensions-invoke"),
                {{QStringLiteral("id"), id}, {QStringLiteral("action"), actionId}, {QStringLiteral("input"), input}});
        }, [this](Async::Result<QJsonObject> result) {
            if (!result.ok() || !result.value->value(QStringLiteral("ok")).toBool())
                statusBar()->showMessage(result.ok() ? result.value->value(QStringLiteral("error")).toString() : result.error.message, 10000);
        });
    });
    refreshExtensions();
    connect(m_playerBar, &PlayerBar::openLibraryRequested, this, &MainWindow::openLibraryFolder);
    connect(m_playerBar, &PlayerBar::sourceDirectoriesRequested, this, &MainWindow::configureSourceDirectories);
    connect(m_playerBar, &PlayerBar::scanEnabledSourcesRequested, this, &MainWindow::scanEnabledSourceDirectories);
    connect(m_playerBar, &PlayerBar::forceRescanRequested, this, &MainWindow::forceRescanEnabledSourceDirectories);
    connect(m_playerBar, &PlayerBar::scanProfileChanged, this, [this](int profile) {
        static const char *const names[3] = {"background", "balanced", "turbo"};
        if (profile >= 0 && profile <= 2) {
            m_state->setSetting(QStringLiteral("scan.profile"), QString::fromLatin1(names[profile]));
        }
    });
    m_playerBar->setScanProfile(scanProfileSetting());
    connect(m_playerBar, &PlayerBar::analysisPowerChanged, this, [this](int power) {
        static const char *const names[3] = {"background", "balanced", "turbo"};
        if (power < 0 || power > 2) {
            return;
        }
        const QString value = QString::fromLatin1(names[power]);
        const QString previous = m_state->setting(QStringLiteral("analysis.power"), QStringLiteral("background"));
        m_state->setSetting(QStringLiteral("analysis.power"), value);
        // Apply live: stop the running scan (completed work is committed as
        // it streams) and restart it at the new power once it exits.
        if (value != previous && m_core->snapshot().analysisRunning) {
            m_audioAnalysisRestartPending = true;
            m_core->post([power](AppCore &core) { core.analysisService()->restartWithPower(power); });
            statusBar()->showMessage(QStringLiteral("Applying %1 analysis power, restarting analysis...").arg(value), 6000);
        }
    });
    m_playerBar->setAnalysisPower(analysisPowerSetting());
    m_playerBar->setShowGuessedPlaceholders(guessedPlaceholdersEnabled());
    connect(m_playerBar, &PlayerBar::showGuessedPlaceholdersChanged, this, [this](bool show) {
        m_state->setSetting(QStringLiteral("scan.guessedPlaceholders"), show ? QStringLiteral("1") : QStringLiteral("0"));
        if (m_librarySource == LibrarySource::Local) {
            refreshArtists();  // apply the new visibility to the browse immediately
        }
    });
    connect(m_playerBar, &PlayerBar::removeMissingTracksRequested, this, &MainWindow::removeMissingTracks);
    connect(m_playerBar, &PlayerBar::listUnsupportedFilesChanged, this, [this](bool show) {
        if (m_freeRoamFileExplorer != nullptr) {
            m_freeRoamFileExplorer->setShowUnsupportedFiles(show);
        }
        if (m_libraryFileExplorer != nullptr) {
            m_libraryFileExplorer->setShowUnsupportedFiles(show);
        }
        m_state->setSetting(QStringLiteral("fileExplorer.showUnsupported"), show ? QStringLiteral("true") : QStringLiteral("false"));
    });
    connect(m_playerBar, &PlayerBar::syncCurrentTrackRatingTagsRequested, this, &MainWindow::syncCurrentTrackRatingTags);
    connect(m_playerBar, &PlayerBar::syncCurrentArtistRatingTagsRequested, this, &MainWindow::syncCurrentArtistRatingTags);
    connect(m_playerBar, &PlayerBar::syncAllSavedRatingTagsRequested, this, &MainWindow::syncAllSavedRatingTags);
    connect(m_playerBar, &PlayerBar::retryPendingRatingTagsRequested, this, &MainWindow::retryPendingRatingTags);
    connect(m_playerBar, &PlayerBar::currentTrackLibraryRequested, this, &MainWindow::jumpToPlayingSong);
    connect(m_playerBar, &PlayerBar::currentTrackFileRequested, this, [this]() {
        const Track current = m_player->currentTrack();
        if (!current.path.isEmpty()) {
            findTrackFile(current);
        }
    });
    connect(m_playerBar, &PlayerBar::currentTrackContextMenuRequested, this, [this](QMenu &menu) {
        const Track current = m_player->currentTrack();
        if (current.path.isEmpty()) return;
        if (current.hasServiceSource()) {
            const auto route = m_core->serviceRouting()->routeTrack(current, ServiceRoutingTable::TrackUse::ExtensionAction);
            if (route.status == ServiceRouteResult::Status::Routed && !route.extensionId.isEmpty()) {
                if (!current.extensionAlbumKey.isEmpty()) {
                    menu.addAction(QStringLiteral("Go to album"), this,
                                   [this, current] {
                        openExtensionTrackDetail(current, ExtensionCatalogue::SubjectKind::Release);
                    });
                }
                if (!current.extensionArtistKey.isEmpty()) {
                    menu.addAction(QStringLiteral("Go to artist"), this,
                                   [this, current] {
                        openExtensionTrackDetail(current, ExtensionCatalogue::SubjectKind::Artist);
                    });
                }
            }
            if (m_ratingSyncController) {
                if (!menu.isEmpty()) menu.addSeparator();
                m_ratingSyncController->appendTrackPersonalMenu(menu, current);
            }
            return;
        }
        menu.addAction(QStringLiteral("Find in library"), this, &MainWindow::jumpToPlayingSong);
        menu.addAction(QStringLiteral("Open containing directory"), this, [this, current]() {
            findTrackFile(current);
        });
    });
    connect(m_playerBar, &PlayerBar::playbackProfileRequested, this, &MainWindow::configurePlaybackProfile);
    connect(m_playerBar, &PlayerBar::playbackResumeRequested, this, &MainWindow::configurePlaybackResume);
    connect(m_playerBar, &PlayerBar::releaseDeviceRequested, this, &MainWindow::releaseHeldOutputDevice);
    connect(m_playerBar, &PlayerBar::stopAfterMinutesRequested,
            m_player, &PlayerClient::armStopAfterMinutes);
    connect(m_playerBar, &PlayerBar::stopAfterCompletionsRequested,
            m_player, &PlayerClient::armStopAfterCompletions);
    connect(m_playerBar, &PlayerBar::stopAfterCancelRequested,
            m_player, &PlayerClient::cancelStopAfter);
    connect(m_playerBar, &PlayerBar::stopAfterCustomRequested, this, [this]() {
        StopAfterDialog dialog(this);
        if (dialog.exec() != QDialog::Accepted) {
            return;
        }
        if (dialog.mode() == StopAfterDialog::Mode::Minutes) {
            m_player->armStopAfterMinutes(dialog.value());
        } else {
            m_player->armStopAfterCompletions(dialog.value());
        }
    });
    m_playerBar->setStopAfterStatus(m_player->stopAfterStatus());
    connect(m_playerBar, &PlayerBar::playbackMenuAboutToShow, this, [this]() {
        m_playerBar->setReleaseDeviceVisible(canReleaseOutputDevice());
    });
    connect(m_playerBar, &PlayerBar::linkRootsRequested, this, &MainWindow::configureLinkRoots);
    connect(m_playerBar, &PlayerBar::radioCustomizationRequested, this, &MainWindow::showRadioCustomization);
    connect(m_playerBar, &PlayerBar::tasteProfilesRequested, this, [this]() {
        TasteProfileDialog dialog(databasePath(), m_core->environment().featuresPath, this, m_core->environment().localCatalogue);
        connect(&dialog, &TasteProfileDialog::startRequested, this, [this](const QString &name) {
            CoreCommand command;
            command.kind = CoreCommand::Kind::StartTasteRadio;
            command.text = name;
            m_core->post(command);
        });
        connect(&dialog, &TasteProfileDialog::stopRequested, this, [this] {
            CoreCommand command; command.kind = CoreCommand::Kind::StopRadio; m_core->post(command);
        });
        connect(&dialog, &TasteProfileDialog::removed, this, [this](const QString &name) {
            if (m_core->snapshot().activeTasteSeedName == name) {
                CoreCommand command; command.kind = CoreCommand::Kind::StopRadio; m_core->post(command);
            }
        });
        dialog.exec();
    });
    connect(m_playerBar, &PlayerBar::genreCurationRequested, this, &MainWindow::showGenreCuration);
    connect(m_playerBar, &PlayerBar::audioAnalysisStartRequested, this, &MainWindow::startAudioAnalysis);
    connect(m_playerBar, &PlayerBar::audioAnalysisCancelRequested, this, &MainWindow::cancelAudioAnalysis);
    connect(m_playerBar, &PlayerBar::analysisStatusRequested, this, &MainWindow::showAnalysisStatus);
    connect(m_playerBar, &PlayerBar::semanticAnalysisEnabledChanged, this, [this](bool enabled) {
        m_state->setSetting(QStringLiteral("analysis.semantic.enabled"),
                            enabled ? QStringLiteral("true") : QStringLiteral("false"));
    });
    connect(m_playerBar, &PlayerBar::semanticProviderSetupRequested,
            this, &MainWindow::configureSemanticProvider);
    connect(m_playerBar, &PlayerBar::semanticModelDownloadRequested,
            this, &MainWindow::downloadSemanticModel);
    m_playerBar->setSemanticAnalysisEnabled(
        m_state->setting(QStringLiteral("analysis.semantic.enabled"), QStringLiteral("false"))
            == QLatin1String("true"));
    connect(m_playerBar, &PlayerBar::duplicateCopiesRequested, this, &MainWindow::showDuplicateCopies);
    connect(m_playerBar, &PlayerBar::mpdSourceRequested, this, &MainWindow::configureMpdSource);
    connect(m_playerBar, &PlayerBar::mpdImportRequested, this, &MainWindow::importMpdLibraryMetadata);
    connect(m_playerBar, &PlayerBar::listeningHistoryRequested, this, &MainWindow::showListeningHistory);
    connect(m_playerBar, &PlayerBar::scrobblersMenuAboutToShow, this, &MainWindow::updateScrobbleBacklogActions);
    connect(m_playerBar, &PlayerBar::backfillStartRequested, this, [this](const QString &service) {
        m_core->queryValue(this, [service](AppCore &core) { return core.startBackfill(service); },
            [this, service](Async::Result<QString> result) {
                if (result.ok()) {
                    QString message;
                    if (*result.value == QLatin1String("already-running")) {
                        message = QStringLiteral("A scrobble backfill is already running");
                    } else if (*result.value == QLatin1String("missing-credentials")) {
                        message = service == QLatin1String("listenbrainz")
                            ? QStringLiteral("Set a ListenBrainz token first")
                            : QStringLiteral("Set Last.fm credentials first");
                    } else if (*result.value == QLatin1String("credential-storage-unavailable")) {
                        message = QStringLiteral("Check ListenBrainz credential storage in the Scrobblers panel");
                    } else if (*result.value == QLatin1String("unknown-service")) {
                        message = QStringLiteral("Unknown backfill service \"%1\"").arg(service);
                    }
                    if (!message.isEmpty()) statusBar()->showMessage(message, 5000);
                }
                updateBackfillStatusDisplay();
            });
    });
    connect(m_playerBar, &PlayerBar::backfillCancelRequested, this, [this] {
        m_core->post([](AppCore &core) { core.cancelBackfill(); });
        statusBar()->showMessage(QStringLiteral("Cancelling scrobble backfill..."), 4000);
    });
    connect(m_playerBar, &PlayerBar::alwaysShowTrayChanged, this, [this](bool enabled) {
        m_state->setSetting(QStringLiteral("tray.alwaysVisible"), enabled ? QStringLiteral("true") : QStringLiteral("false"));
    });
    connect(m_playerBar, &PlayerBar::trackInfoPaneVisibleChanged, this, &MainWindow::applyTrackInfoPaneVisible);
    connect(m_playerBar, &PlayerBar::tabBarVisibleChanged, this, &MainWindow::applyTabBarVisible);
    connect(m_playerBar, &PlayerBar::customizeTabsRequested, this, &MainWindow::openCustomizeTabBarDialog);
    m_playerBar->setRecoveryFolderAvailable(bool(m_core->environment().localCatalogue));
    connect(m_playerBar, &PlayerBar::recoveryFolderRequested, this, [this] {
        RecoveryFolderDialog::open(*m_core, this);
    });
    connect(m_playerBar, &PlayerBar::trackInfoPaneSettingsRequested, this, &MainWindow::configureTrackInfoPanel);
    connect(m_playerBar, &PlayerBar::albumArtResolutionRequested, this, &MainWindow::configureAlbumArtResolution);
    connect(m_playerBar, &PlayerBar::artworkCacheRequested, this, &MainWindow::configureArtworkCache);
    connect(m_playerBar, &PlayerBar::playlistMetadataDisplayRequested, this, &MainWindow::configurePlaylistMetadataDisplay);
    connect(m_playerBar, &PlayerBar::searchRankingRequested, this, &MainWindow::configureSearchRanking);
    connect(m_playerBar, &PlayerBar::keybindingsRequested, this, &MainWindow::configureKeybindings);
    connect(m_playerBar, &PlayerBar::resetPanelOrderRequested, this, &MainWindow::resetPanelOrder);
    connect(m_playerBar, &PlayerBar::resetViewPreferencesRequested, this, &MainWindow::resetViewPreferences);
    connect(m_playerBar, &PlayerBar::panelOrderRequested, this, &MainWindow::openPanelOrderDialog);
    connect(m_playerBar, &PlayerBar::queueClearRequested, this, &MainWindow::clearQueue);
    connect(m_playerBar, &PlayerBar::queueClearPlayNextPriorityRequested, this, &MainWindow::clearPlayNextPriority);
    connect(m_playerBar, &PlayerBar::queueSaveAsRequested, this, &MainWindow::saveCurrentQueueAs);
    connect(m_playerBar, &PlayerBar::queueRestorePreviousRequested, this, &MainWindow::restorePreviousQueue);
    connect(m_playerBar, &PlayerBar::queueMergeSavedRequested, this, &MainWindow::mergeSavedQueueViaPlayNext);
    connect(m_playerBar, &PlayerBar::queueSavedLimitRequested, this, &MainWindow::configureSavedQueueLimit);
    connect(m_playerBar, &PlayerBar::stopRadioRequested, this, [this]() {
        m_core->post([](AppCore &core) { core.stopRadio(); });
        statusBar()->showMessage(QStringLiteral("Radio stopped, queue kept"), 4000);
    });
    connect(m_playerBar, &PlayerBar::radioMenuAboutToShow, this, [this]() {
        m_playerBar->setRadioAdventurous(m_core->snapshot().radioAdventurous);
        m_playerBar->setRadioAnchorMode(m_core->snapshot().radioAnchorMode);
    });
    connect(m_playerBar, &PlayerBar::radioAdventurousChanged, this, [this](bool on) {
        m_core->post([on](AppCore &core) { core.setRadioAdventurous(on); });
    });
    connect(m_playerBar, &PlayerBar::radioAnchorModeChanged, this, [this](const QString &mode) {
        m_core->post([mode](AppCore &core) { core.setRadioAnchorMode(mode); });
    });
    connect(m_playerBar, &PlayerBar::radioExplorationSettingsRequested, this, [this]() {
        bool ok = false;
        const int percent = QInputDialog::getInt(
            this, QStringLiteral("Radio exploration"),
            QStringLiteral("How far radio strays from the seed's mood (0 = conservative, 100 = adventurous):"),
            m_core->snapshot().radioExploration, 0, 100, 5, &ok);
        if (ok) {
            m_core->post([percent](AppCore &core) { core.setRadioExploration(percent, true); });
        }
    });
    connect(m_playerBar, &PlayerBar::radioBatchSizeSettingsRequested, this, [this]() {
        bool ok = false;
        const int size = QInputDialog::getInt(
            this, QStringLiteral("Radio batch size"),
            QStringLiteral("Picks to queue ahead at a time (1 = generate one at a time, as needed):"),
            m_core->snapshot().radioBatchSize, 1, 100, 1, &ok);
        if (ok) {
            m_core->post([size](AppCore &core) { core.setRadioBatchSize(size); });
        }
    });
    connect(m_playerBar, &PlayerBar::radioRefillThresholdSettingsRequested, this, [this]() {
        bool ok = false;
        const int padding = QInputDialog::getInt(
            this, QStringLiteral("Radio refill padding"),
            QStringLiteral("Start loading a new batch when this many queued tracks remain:"),
            m_core->snapshot().radioRefillThreshold, 0, 100, 1, &ok);
        if (ok) {
            m_core->post([padding](AppCore &core) { core.setRadioRefillThreshold(padding); });
        }
    });
    connect(m_playerBar, &PlayerBar::startRadioFromCurrentRequested, this, [this]() {
        const Track current = m_player->currentTrack();
        if (current.path.isEmpty()) {
            statusBar()->showMessage(QStringLiteral("Start radio: nothing is playing"), 4000);
            return;
        }
        startRadioFromSeed(current.path);
    });
    connect(m_playerBar, &PlayerBar::startArtistRadioFromCurrentRequested, this, [this]() {
        const Track current = m_player->currentTrack();
        if (current.artistName.trimmed().isEmpty()) {
            statusBar()->showMessage(QStringLiteral("Start artist radio: nothing is playing"), 4000);
            return;
        }
        startArtistRadio(current.artistName);
    });
    connect(m_playerBar, &PlayerBar::rediscoveryMixRequested, this, [this]() {
        startMix(QStringLiteral("rediscovery"));
    });
    connect(m_playerBar, &PlayerBar::deepCutsMixRequested, this, [this]() {
        startMix(QStringLiteral("deepcuts"));
    });
    connect(m_playerBar, &PlayerBar::playlistNewRequested, this, [this]() {
        switchMainView(MainView::Playlist);
        ensurePlaylistView()->createPlaylist();
    });
    connect(m_playerBar, &PlayerBar::manageScrobblersRequested, this, &MainWindow::manageScrobblers);
    connect(m_playerBar, &PlayerBar::lastFmSettingsRequested, this, &MainWindow::showLastFmSettings);
    connect(m_playerBar, &PlayerBar::scrobbleOfflineChanged, this, &MainWindow::setScrobbleOffline);
    connect(m_playerBar, &PlayerBar::previousRequested, this, &MainWindow::playPreviousTrack);
    connect(m_playerBar, &PlayerBar::playPauseRequested, this, &MainWindow::togglePlayback);
    connect(m_playerBar, &PlayerBar::nextRequested, this, &MainWindow::playNextTrack);
    connect(m_playerBar, &PlayerBar::repeatModeChangeRequested, this, [this](RepeatMode mode) {
        m_player->setRepeatMode(mode);
    });
    connect(m_playerBar, &PlayerBar::shuffleModeChangeRequested, this, [this](ShuffleMode mode) {
        m_player->setShuffleMode(mode);
    });
    connect(m_playerBar, &PlayerBar::libraryShuffleSettingsRequested, this, [this]() {
        bool ok = false;
        const int percent = QInputDialog::getInt(
            this, QStringLiteral("Library shuffle"),
            QStringLiteral("Chance to pull a track from the whole library on each advance (%):"),
            m_player->libraryShufflePercent(), 0, 100, 5, &ok);
        if (ok) {
            m_player->setLibraryShufflePercent(percent);
        }
    });
    connect(m_playerBar, &PlayerBar::radioShuffleSettingsRequested, this, [this]() {
        bool ok = false;
        const int percent = QInputDialog::getInt(
            this, QStringLiteral("Radio shuffle"),
            QStringLiteral("Chance to pull a radio pick from the library on each advance (%):"),
            m_player->radioShufflePercent(), 0, 100, 5, &ok);
        if (ok) {
            m_player->setRadioShufflePercent(percent);
        }
    });
    connect(m_playerBar, &PlayerBar::stopRequested, m_player, &PlayerClient::stop);
    connect(m_playerBar, &PlayerBar::seekRequested, m_playback, &BackendClient::seek);
    connect(m_playerBar, &PlayerBar::volumeChanged, this, [this](int volume) {
        const int clamped = std::clamp(volume, 0, 100);
        m_player->setVolume(static_cast<double>(clamped) / 100.0);
    });
    connect(m_playerBar, &PlayerBar::currentTrackRatingChanged, this, [this](int rating) {
        if (!m_player->currentTrack().path.isEmpty()) {
            applyTrackRating(m_player->currentTrack(), rating, QStringLiteral("player_bar"));
        }
    });
    connect(m_trackTable, &TrackTable::findFileRequested, this, &MainWindow::findTrackFile);
    connect(m_trackTable, &TrackTable::propertiesRequested, this, &MainWindow::showTrackProperties);
    connect(m_trackTable, &TrackTable::addToPlaylistRequested, this, &MainWindow::openAddToPlaylistDialog);
    connect(m_trackTable, &TrackTable::startRadioRequested, this, &MainWindow::startRadioFromTracks);
    connect(m_trackTable, &TrackTable::startArtistRadioRequested, this, &MainWindow::startArtistRadio);
    connect(m_rightSidebar, &RightSidebar::findFileRequested, this, &MainWindow::findTrackFile);
    connect(m_rightSidebar, &RightSidebar::addToPlaylistRequested, this, &MainWindow::openAddToPlaylistDialog);
    connect(m_rightSidebar, &RightSidebar::propertiesRequested, this, &MainWindow::showTrackProperties);
    connect(m_rightSidebar, &RightSidebar::startRadioRequested, this, &MainWindow::startRadioFromTracks);
    connect(m_rightSidebar, &RightSidebar::trackFlagChanged, this, &MainWindow::applyTrackFlag);
    connect(m_rightSidebar, &RightSidebar::saveQueueAsRequested, this, &MainWindow::saveCurrentQueueAs);
    connect(m_rightSidebar, &RightSidebar::restorePreviousQueueRequested, this, &MainWindow::restorePreviousQueue);
    connect(m_rightSidebar, &RightSidebar::unlinkQueueFromPlaylistRequested, this, &MainWindow::unlinkQueueFromPlaylist);
    connect(m_rightSidebar, &RightSidebar::trackLibraryRequested, this, &MainWindow::revealTrackInLibrary);
    connect(m_rightSidebar, &RightSidebar::artistRequested, this, &MainWindow::jumpToTrackInfoArtist);
    connect(m_rightSidebar, &RightSidebar::albumRequested, this, &MainWindow::jumpToTrackInfoAlbum);
    connect(m_playback, &BackendClient::positionChanged, this, &MainWindow::updatePlaybackPosition);
    connect(m_playback, &BackendClient::durationChanged, this, &MainWindow::updatePlaybackPosition);
    connect(m_playback, &BackendClient::outputStatusChanged, this, &MainWindow::updateOutputIndicator);
    connect(m_playback, &BackendClient::stateChanged, this, [this](PlaybackBackend::State state) {
        // Buffering holds the intent to play (the output may be on its way
        // back), so the button offers a pause.
        m_playerBar->setPlaying(state == PlaybackBackend::State::Playing
                                || state == PlaybackBackend::State::Buffering);
        if (state == PlaybackBackend::State::Playing) {
            const auto &track = m_core->snapshot().currentTrack;
            if (track.hasServiceSource() && m_core->snapshot().notifyScrobbler)
                statusBar()->showMessage(QStringLiteral("Playing %1").arg(trackdisplay::title(track)), 3000);
            maybeAutoplayQueueTopUp();
        }
    });
    connect(m_playback, &BackendClient::errorOccurred, this, [this](const QString &error) {
        if (!error.isEmpty()) {
            statusBar()->showMessage(QStringLiteral("Playback error: %1").arg(error), 10000);
            const QString code = m_core ? m_core->snapshot().playbackErrorCode : QString();
            m_statusCode = code.isEmpty() ? QStringLiteral("playback_error") : code;
        }
    });

    rebuildNavigationShortcuts();
    auto *jumpToPlayingShortcut = new QShortcut(QKeySequence(QStringLiteral("o")), this);
    connect(jumpToPlayingShortcut, &QShortcut::activated, this, [this]() {
        if (qobject_cast<QLineEdit *>(QApplication::focusWidget()) != nullptr) {
            return;
        }
        if (m_mainView == MainView::Queue) {
            ensureQueueScreen()->revealCurrentPlaying();
            return;
        }
        if (m_mainView == MainView::Playlist && ensurePlaylistView()->revealNowPlaying()) {
            return;
        }
        jumpToPlayingSong();
    });

    auto *repeatShortcut = new QShortcut(QKeySequence(QStringLiteral("r")), this);
    connect(repeatShortcut, &QShortcut::activated, this, [this]() {
        if (qobject_cast<QLineEdit *>(QApplication::focusWidget()) != nullptr) {
            return;
        }
        m_playerBar->cycleRepeatMode();
    });

    auto *shuffleShortcut = new QShortcut(QKeySequence(QStringLiteral("s")), this);
    connect(shuffleShortcut, &QShortcut::activated, this, [this]() {
        if (qobject_cast<QLineEdit *>(QApplication::focusWidget()) != nullptr) {
            return;
        }
        m_playerBar->cycleShuffleMode();
    });

    m_albumGrid->setArtworkCache(m_artworkCache);
    m_trackTable->setArtworkCache(m_artworkCache);
    m_trackTable->setExtensionArtworkFetcher([this](const Track &track, std::function<void(QImage)> done) {
        fetchExtensionTrackThumbnail(track, std::move(done));
    });
    m_rightSidebar->setArtworkCache(m_artworkCache);
    m_rightSidebar->setExtensionArtworkFetcher([this](const Track &track, std::function<void(QImage)> done) {
        fetchExtensionTrackThumbnail(track, std::move(done));
    });
    updateQueueLoadMoreState();
    connect(m_albumGrid, &AlbumGrid::artworkRequestSizeChanged, this, &MainWindow::scheduleArtworkBudgetUpdate);
    loadPlaybackProfile();
    loadPlaybackResumeSettings();
    loadViewSettings();
    if (m_requestedView != MainView::ExtensionCatalogue) m_requestedView.reset();
    if (m_requestedCompactMenu) applyCompactMenu(*std::exchange(m_requestedCompactMenu, {}));
    loadSearchRankingConfig();
    adoptQueueSession();
    syncRadioUiState();
    refreshSavedQueuePlaylistEntries();
    loadExplorerState();
    const bool localSource = m_librarySource == LibrarySource::Local;
    m_core->post([localSource](AppCore &core) { core.scanService()->setLocalSource(localSource); core.ratingSyncService()->setLocalSource(localSource); });
    m_playerBar->setScrobbleOffline(scrobbleOffline());
    configureListenBrainz();
    configureLastFm();
    loadExistingLibrary();
    StartupTiming::mark("initial_library_requested");
    if (m_afterLoading) QTimer::singleShot(0, this, std::exchange(m_afterLoading, {}));
    // AppCore restores playback once per process.
    // Resume the lazy fill if a previous run left placeholder rows (e.g. closed
    // mid-fill or after a canceled scan). Deferred so the window shows first.
    QTimer::singleShot(0, this, [this] {
        StartupTiming::mark("metadata_pump_start");
        pumpMetadataFill();
        StartupTiming::mark("metadata_pump_posted");
        StartupTiming::finish(StartupTiming::Frontend);
    });
}

MainWindow::~MainWindow()
{
    for (const auto &load : std::as_const(m_annotationLoads)) delete load.receiver;
    cancelSemanticStatusRequest();
}


void MainWindow::syncRadioUiState()
{
    const bool active = m_player != nullptr && m_player->radioActive();
    m_playerBar->setRadioActive(active);
    m_rightSidebar->setRadioActive(active);
    if (m_queueScreen != nullptr) {
        m_queueScreen->setRadioActive(active);
    }
}

void MainWindow::openLibraryFolder()
{
    const QString root = QFileDialog::getExistingDirectory(this, QStringLiteral("Choose music library directory"));
    if (root.isEmpty()) {
        return;
    }

    startScan(root);
}

void MainWindow::setCloseHandler(std::function<void()> handler)
{
    m_closeHandler = std::move(handler);
}

void MainWindow::setLegacyAdoptionHandler(std::function<void()> handler)
{
    m_playerBar->setLegacyAdoptionAvailable(bool(handler));
    if (!handler) return;
    connect(m_playerBar, &PlayerBar::legacyAdoptionRequested, this, [this, handler = std::move(handler)] {
        if (QMessageBox::question(this, QStringLiteral("Close the library for legacy adoption?"),
                QStringLiteral("Close the player and open legacy library adoption. You can review the source before selecting a generation."),
                QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel) == QMessageBox::Yes)
            handler();
    });
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    event->ignore();
    if (m_closeHandler) m_closeHandler();
    else {
        persistViewState();
        m_core->releaseWindow();
    }
}


void MainWindow::changeEvent(QEvent *event)
{
    QMainWindow::changeEvent(event);
    if (event->type() == QEvent::PaletteChange
        || event->type() == QEvent::ApplicationPaletteChange
        || event->type() == QEvent::StyleChange
        || event->type() == QEvent::ThemeChange) {
        const auto refreshTheme = [this]() {
            restylePanelBorders(true);
            if (m_artistSidebar != nullptr) m_artistSidebar->refreshTheme();
            if (m_albumGrid != nullptr) m_albumGrid->refreshTheme();
            if (m_trackTable != nullptr) m_trackTable->refreshTheme();
            if (m_musicExplorerView != nullptr) m_musicExplorerView->refreshTheme();
            if (m_rightSidebar != nullptr) m_rightSidebar->refreshTheme();
            if (m_queueScreen != nullptr) m_queueScreen->refreshTheme();
            if (m_playlistView != nullptr) m_playlistView->refreshTheme();
            if (m_libraryFileExplorer != nullptr) m_libraryFileExplorer->refreshTheme();
            if (m_freeRoamFileExplorer != nullptr) m_freeRoamFileExplorer->refreshTheme();
            if (m_searchView != nullptr) m_searchView->refreshTheme();
            if (m_catalogueView != nullptr) m_catalogueView->refreshTheme();
        };
        refreshTheme();
        QTimer::singleShot(0, this, refreshTheme);
        if (m_playerBar != nullptr) {
            m_playerBar->scheduleThemeRefresh();
            if (m_navBar) m_navBar->scheduleThemeRefresh();
        }
    } else if (event->type() == QEvent::WindowStateChange) {
        const auto *stateEvent = static_cast<const QWindowStateChangeEvent *>(event);
        const bool wasMinimized = (stateEvent->oldState() & Qt::WindowMinimized) != 0;
        const bool nowMinimized = isMinimized();
        if (nowMinimized && !wasMinimized) {
            if (m_albumGrid != nullptr) {
                m_albumGrid->releaseArtwork();
            }
            if (m_musicExplorerView != nullptr) {
                m_musicExplorerView->releaseArtwork();
            }
            if (m_artworkCache != nullptr) {
                QMetaObject::invokeMethod(m_artworkCache, "releaseCacheMemory", Qt::QueuedConnection);
            }
            if (m_libraryReader != nullptr) {
                m_libraryReader->releaseIdleMemory(/*dropBrowseIndex=*/false);
            }
            if (m_libraryWriter != nullptr) {
                m_libraryWriter->releaseIdleMemory();
            }
            if (m_core->isReady()) {
                m_core->post([](AppCore &core) { core.trimMemoryCaches(); });
            }
            muzaiten::AllocatorTuning::reclaimUnusedMemory();
        } else if (!nowMinimized && wasMinimized) {
            if (m_albumGrid != nullptr) {
                m_albumGrid->reloadArtwork();
            }
            if (m_musicExplorerView != nullptr) {
                m_musicExplorerView->reloadArtwork();
            }
        }
    }
}

void MainWindow::showStartupFailure(const QString &summary)
{
    if (!m_loadingPage) return;
    m_loadingPage->setTextFormat(Qt::PlainText);
    m_loadingPage->setText(summary);
    m_afterLoading = {};
    m_navBar->setEnabled(false);
    m_playerBar->setEnabled(false);
}

void MainWindow::persistViewState()
{
    if (!m_state) return;
    if (m_ratingSyncController) m_ratingSyncController->flushPendingEdits(true);
    QHash<QString, QVector<QPair<quint64, AppCore::TrackFlagEdit>>> pendingFlagsByKind;
    for (auto it = m_pendingFlagEdits.cbegin(); it != m_pendingFlagEdits.cend(); ++it) {
        if (!it->inFlight || it->desired != it->inFlightValue) {
            pendingFlagsByKind[it.key().second].push_back({it->editEpoch, {
                it->path.isEmpty() ? it.key().first : it->path,
                it->desired,
                it->ownerKey,
                it->recordingId,
                it->extensionListingId,
                it->queueOccurrenceId,
            }});
        }
    }
    m_pendingFlagEdits.clear();
    m_inFlightFlagKinds.clear();
    for (auto it = pendingFlagsByKind.begin(); it != pendingFlagsByKind.end(); ++it) {
        auto &entries = it.value();
        std::sort(entries.begin(), entries.end(), [](const auto &a, const auto &b) {
            return a.first != b.first ? a.first < b.first : a.second.path < b.second.path;
        });
        QVector<AppCore::TrackFlagEdit> batch;
        batch.reserve(entries.size());
        for (const auto &entry : entries) batch.push_back(entry.second);
        const QString flag = it.key();
        m_core->post([flag, batch = std::move(batch)](AppCore &core) {
            core.setTrackFlagsForSongsAsync(flag, batch, {});
        });
    }
    cancelLibraryFilePlayback();
    cancelSemanticStatusRequest();
    saveAllViewSettings();
}

void MainWindow::restylePanelBorders(bool force)
{
    if (m_restylingPanelBorders || !m_artistSidebar || !m_centerSplitter) return;
    QScopedValueRollback restyleGuard(m_restylingPanelBorders, true);
    setStyleSheetIfChanged(m_artistSidebar, mainArtistSidebarStyleSheet(m_artistSidebar), force);
    setStyleSheetIfChanged(m_centerSplitter, mainCenterFrameStyleSheet(m_centerSplitter), force);
    if (m_albumGrid != nullptr && !m_albumGrid->styleSheet().isEmpty()) {
        m_albumGrid->setStyleSheet(QString());
    }
}

void MainWindow::startScan(const QString &rootPath) { m_scanController->startScan(rootPath); }
void MainWindow::startScan(const QString &rootPath, int scanRootId) { m_scanController->startScan(rootPath, scanRootId); }
void MainWindow::scanEnabledSourceDirectories() { m_scanController->scanEnabledSourceDirectories(); }
void MainWindow::forceRescanEnabledSourceDirectories() { m_scanController->forceRescanEnabledSourceDirectories(); }
void MainWindow::scanSourceRoots(const QVector<ScanRoot> &roots) { m_scanController->scanSourceRoots(roots); }
void MainWindow::cancelScan()
{
    cancelLibraryFilePlayback();
    m_scanController->cancelScan();
}
void MainWindow::scheduleIncrementalRefresh() { m_scanController->scheduleIncrementalRefresh(); }
void MainWindow::flushIncrementalRefresh() { m_scanController->flushIncrementalRefresh(); }
int MainWindow::scanProfileSetting() const { return m_scanController->scanProfileSetting(); }
int MainWindow::analysisPowerSetting() const { return m_scanController->analysisPowerSetting(); }
bool MainWindow::guessedPlaceholdersEnabled() const { return m_scanController->guessedPlaceholdersEnabled(); }
void MainWindow::pumpMetadataFill() { m_scanController->pumpMetadataFill(); }
void MainWindow::startMetadataFill(const QStringList &paths) { m_scanController->startMetadataFill(paths); }
void MainWindow::ensureDirectoryScanned(const QString &directory) { m_scanController->ensureDirectoryScanned(directory); }

void MainWindow::removeMissingTracks()
{
    if (m_libraryReader->readsLocalCatalogue()) {
        statusBar()->showMessage(QStringLiteral("Rescan Core library sources to refresh missing files"), 5000);
        return;
    }
    readLibrary([](LibraryReader::Stores &stores) { return stores.library.missingTrackPaths(); }, [this](QStringList paths) {
        if (paths.isEmpty()) { statusBar()->showMessage(QStringLiteral("No missing tracks to remove"), 5000); return; }
        if (QMessageBox::question(this, QStringLiteral("Remove missing tracks"),
            QStringLiteral("Permanently remove %1 track(s) whose files are gone from the library?").arg(paths.size())) != QMessageBox::Yes) return;
        auto removedPaths = std::make_shared<QStringList>();
        writeLibrary(LibraryWriter::Store::Library | LibraryWriter::Store::Playlists,
                     [paths, removedPaths](LibraryWriter::Stores &stores, QString &error) {
            const auto deleted = stores.library.removeMissingTracks(paths);
            if (!deleted) {
                error = stores.library.lastError();
                return false;
            }
            *removedPaths = *deleted;
            if (!removedPaths->isEmpty() && stores.playlists.markItemsMissing(*removedPaths) < 0) {
                error = stores.playlists.lastError();
                return false;
            }
            return true;
        }, [this, removedPaths] {
            if (!removedPaths->isEmpty()) {
                const QSet<QString> removedSet(removedPaths->cbegin(), removedPaths->cend());
                m_core->post([removedSet](AppCore &core) {
                    QVector<int> rows;
                    const auto &queue = core.player()->queue();
                    for (int row = 0; row < queue.size(); ++row) {
                        if (removedSet.contains(queue[row].path)) rows.append(row);
                    }
                    if (!rows.isEmpty()) core.player()->removeRows(rows);
                });
                if (m_playlistView) m_playlistView->reloadPlaylists();
                refreshArtists();
                refreshLibraryFileExplorer();
            }
            statusBar()->showMessage(QStringLiteral("Removed %1 missing track(s)").arg(removedPaths->size()), 5000);
        });
    });
}

void MainWindow::applyCurrentArtwork(const QImage &image)
{
    if (image.isNull()) return;
    m_rightSidebar->setAlbumArt(image);
    m_playerBar->setAlbumArt(image);
    const QString cacheDir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    if (!cacheDir.isEmpty()) {
        QDir().mkpath(cacheDir);
        const QString coverPath = cacheDir + QStringLiteral("/now-playing-cover.png");
        if (image.scaled(512, 512, Qt::KeepAspectRatio, Qt::SmoothTransformation).save(coverPath, "PNG")) {
            const QUrl coverUrl = QUrl::fromLocalFile(coverPath);
            m_core->post([coverUrl](AppCore &core) {
                if (core.mpris()) core.mpris()->setArtworkUrl(coverUrl);
            });
        }
    }
}

void MainWindow::onArtworkReady(const QString &token, const ArtworkImage &image, quint64 generation)
{
    if (token == QStringLiteral("current") && generation == m_currentArtGeneration && !image.isNull()) {
        applyCurrentArtwork(artworkImageToQImage(image));
    }
}

void MainWindow::onArtworkMissing(const QString &token, quint64 generation)
{
    if (token == QStringLiteral("current") && generation == m_currentArtGeneration) {
        m_rightSidebar->setAlbumArt(QString());
        m_playerBar->setAlbumArt(QString());
        m_core->post([](AppCore &core) {
            if (core.mpris()) core.mpris()->setArtworkUrl(QUrl{});
        });
    }
}

void MainWindow::loadExistingLibrary()
{
    m_artistSidebar->setGroupingAvailable(browsingLocalCatalogue());
    readLibrary([](LibraryReader::Stores &stores) { return stores.mpdSourceId(); }, [this](qint64 id) {
        m_mpdSourceId = id;
        m_artistSidebar->setMpdAvailable(id > 0);
        if (m_librarySource == LibrarySource::Mpd && id <= 0) m_librarySource = LibrarySource::Local;
        m_artistSidebar->setLibrarySourceIndex(m_librarySource == LibrarySource::Mpd ? 1 : 0);
        m_artistSidebar->setGroupingAvailable(browsingLocalCatalogue());
        refreshArtists();
    });
}


bool MainWindow::browsingLocalCatalogue() const
{
    return m_libraryReader->readsLocalCatalogue() && m_librarySource == LibrarySource::Local;
}

void MainWindow::readLocalCatalogue(QObject *context, LibraryReader::CatalogueQuery query,
    std::function<void(LibraryReader::CatalogueRows)> done)
{
    if (m_librarySourcesChanging) return;
    query.showPlaceholders = guessedPlaceholdersEnabled();
    query.groupMode = m_artistSidebar->groupMode();
    const auto revision = context ? ++m_readRevisions[context] : 1;
    const auto epoch = m_catalogueEpoch;
    auto *request = context ? context : new QObject(this);
    m_libraryReader->localCatalogue(request, revision, std::move(query),
        [this, request, ephemeral = !context, revision, epoch, done = std::move(done)](auto result) mutable {
            if (ephemeral) request->deleteLater();
            if (epoch != m_catalogueEpoch || !browsingLocalCatalogue()) return;
            if (!ephemeral && revision != m_readRevisions.value(request)) return;
            if (result.ok()) done(std::move(*result.value));
            else if (result.status == Async::Status::Failed)
                showLibraryReadError(ephemeral ? nullptr : request, result.error);
        });
}

void MainWindow::refreshArtists()
{
    if (browsingLocalCatalogue()) {
        if (m_catalogueRefresh) m_catalogueRefresh->stop();
        if (m_searchInvalidationDeferred && !m_core->snapshot().scanBusy && m_searchView) {
            m_searchInvalidationDeferred = false;
            m_searchView->invalidateIndex(databasePath());
        }
        if (m_mainView != MainView::LibraryPanels && m_mainView != MainView::LibraryMusicExplorer) return;
    }
    m_artistSidebar->setEmptyMessage(QStringLiteral("Loading artists…"));
    const auto source = m_librarySource;
    const bool guessed = guessedPlaceholdersEnabled();
    const auto loaded = [this, source](QVector<Artist> artists) {
        if (source != m_librarySource) return;
        m_hasConfirmedArtists = true;
        m_confirmedArtistsSource = source;
        const QString sidebarArtistBefore = m_artistSidebar->currentArtistKey();
        m_artistSidebar->setArtists(artists);
        if (browsingLocalCatalogue() && m_currentArtist.isEmpty() && !m_coreArtist.isEmpty()
            && m_artistSidebar->selectArtist(m_coreArtist, false)) {
            restoreCurrentSourceSelection();
        }
        noteLibraryAlbumCount(artists);
        if (m_panelSearch) m_panelSearch->refreshPanel(MainPanelId::Artists);
        const bool preserveCursor = !sidebarArtistBefore.isEmpty() && sidebarArtistBefore != m_currentArtist
            && m_artistSidebar->currentArtistKey() == sidebarArtistBefore;
        const bool currentPresent = !browsingLocalCatalogue() || std::ranges::any_of(artists, [this](const Artist &artist) {
            return artist.selectionKey() == m_currentArtist;
        });
        if (currentPresent && !m_currentArtist.isEmpty()
            && (preserveCursor || m_artistSidebar->selectArtist(m_currentArtist, false))) {
            showArtist(m_currentArtist, true, false);
            return;
        }
        m_currentArtist.clear();
        m_selectedAlbumTitles.clear();
        m_selectedAlbumTitle.clear();
        m_loadedPanelArtist.clear();
        m_loadedPanelAlbumFilter.clear();
        m_loadedPanelSource = source;
        if (!artists.isEmpty()) {
            const auto key = artists.first().selectionKey();
            m_artistSidebar->selectArtist(key);
            showArtist(key, true, true);
        } else {
            m_confirmedAlbumsArtist.clear();
            m_confirmedTracksArtist.clear();
            m_confirmedTracksAlbumFilter.clear();
            m_albumFailureBanner->clearError();
            m_trackFailureBanner->clearError();
            m_visibleAlbums.clear();
            m_albumGrid->setAlbums({});
            m_trackTable->setTracks({});
            if (browsingLocalCatalogue()) {
                if (m_musicExplorerView) m_musicExplorerView->setAlbums({});
            } else {
                rememberCurrentSourceSelection();
            }
        }
    };
    if (browsingLocalCatalogue()) {
        readLocalCatalogue(m_artistRequests, {LibraryReader::CatalogueQuery::Page::Artists},
            [loaded](auto rows) { loaded(std::move(rows.artists)); });
    } else {
        readLibrary(m_artistRequests, [source, guessed](LibraryReader::Stores &stores) {
            stores.library.setGuessedPlaceholdersVisible(guessed);
            return source == LibrarySource::Mpd ? stores.mpdAlbumArtists() : stores.library.albumArtists();
        }, loaded);
    }
}



void MainWindow::selectArtist(const QString &artistName)
{
    clearPendingReveal();
    showArtist(artistName, false, true);
}

void MainWindow::showArtist(const QString &artistName, bool forceReload, bool clearAlbumSelectionOnArtistChange)
{
    if (artistName.isEmpty()) {
        return;
    }

    const bool artistChanged = m_currentArtist != artistName;
    const QStringList nextAlbumFilters = (artistChanged && clearAlbumSelectionOnArtistChange)
        ? QStringList()
        : m_selectedAlbumTitles;
    const QString nextAlbumFilter = albumFilterKey(nextAlbumFilters);
    const bool sourceChanged = m_loadedPanelSource != m_librarySource;
    const bool albumFilterChanged = m_loadedPanelAlbumFilter != nextAlbumFilter;
    const bool shouldReload = forceReload
        || artistChanged
        || m_loadedPanelArtist != artistName
        || sourceChanged
        || albumFilterChanged
        || m_loadedPanelArtist.isEmpty();

    if (!shouldReload) {
        return;
    }

    if (artistChanged) {
        m_albumFailureBanner->clearError();
        m_trackFailureBanner->clearError();
        if (m_musicExplorerView) m_musicExplorerView->clearAlbumLoadError();
    }
    if (artistChanged && browsingLocalCatalogue()) {
        m_visibleAlbums.clear();
        m_albumGrid->setAlbums({});
        m_trackTable->setTracks({});
        if (m_musicExplorerView) m_musicExplorerView->setAlbums({});
    }
    m_currentArtist = artistName;
    m_selectedAlbumTitles = nextAlbumFilters;
    m_selectedAlbumTitle = m_selectedAlbumTitles.size() == 1 ? m_selectedAlbumTitles.first() : QString();
    rememberCurrentSourceSelection();
    refreshAlbumGrid(forceReload || artistChanged);
    refreshTrackTable();
    m_loadedPanelArtist = m_currentArtist;
    m_loadedPanelAlbumFilter = albumFilterKey(m_selectedAlbumTitles);
    m_loadedPanelSource = m_librarySource;
    saveExplorerState();
}

void MainWindow::selectAlbumFilter(const QString &albumTitle)
{
    clearPendingReveal();
    m_selectedAlbumTitles = (m_selectedAlbumTitles.size() == 1 && m_selectedAlbumTitles.first() == albumTitle)
        ? QStringList()
        : QStringList{albumTitle};
    m_selectedAlbumTitle = m_selectedAlbumTitles.size() == 1 ? m_selectedAlbumTitles.first() : QString();
    rememberCurrentSourceSelection();
    refreshAlbumGrid();
    refreshTrackTable();
    m_loadedPanelArtist = m_currentArtist;
    m_loadedPanelAlbumFilter = albumFilterKey(m_selectedAlbumTitles);
    m_loadedPanelSource = m_librarySource;
    saveExplorerState();
}

void MainWindow::narrowAlbumFilters(const QStringList &albumTitles)
{
    clearPendingReveal();
    const QStringList nextAlbumTitles = normalizedAlbumTitles(albumTitles);
    if (nextAlbumTitles.isEmpty() || nextAlbumTitles == m_selectedAlbumTitles) {
        return;
    }
    m_selectedAlbumTitles = nextAlbumTitles;
    m_selectedAlbumTitle = m_selectedAlbumTitles.size() == 1 ? m_selectedAlbumTitles.first() : QString();
    rememberCurrentSourceSelection();
    refreshAlbumGrid();
    refreshTrackTable();
    m_loadedPanelArtist = m_currentArtist;
    m_loadedPanelAlbumFilter = albumFilterKey(m_selectedAlbumTitles);
    m_loadedPanelSource = m_librarySource;
    saveExplorerState();
}

void MainWindow::setAlbumNarrowFromGrid(const QStringList &albumTitles)
{
    clearPendingReveal();
    // Live "narrowing follows selection" path from the album grid (cursor moves,
    // mark changes). Unlike narrowAlbumFilters it refreshes only the track table
    // and updates the grid's narrow highlight in place — no album-grid rebuild —
    // so it is cheap enough to run on every keystroke. An empty set clears the
    // narrowing (back to the whole artist).
    const QStringList next = normalizedAlbumTitles(albumTitles);
    if (next == m_selectedAlbumTitles) {
        return;
    }
    m_selectedAlbumTitles = next;
    m_selectedAlbumTitle = next.size() == 1 ? next.first() : QString();
    rememberCurrentSourceSelection();
    refreshTrackTable();
    m_albumGrid->setSelectedAlbumTitle(m_selectedAlbumTitle);
    m_loadedPanelArtist = m_currentArtist;
    m_loadedPanelAlbumFilter = albumFilterKey(m_selectedAlbumTitles);
    m_loadedPanelSource = m_librarySource;
    saveExplorerState();
}

void MainWindow::clearAlbumFilter()
{
    clearPendingReveal();
    if (m_selectedAlbumTitles.isEmpty()) {
        return;
    }
    m_selectedAlbumTitles.clear();
    m_selectedAlbumTitle.clear();
    rememberCurrentSourceSelection();
    refreshAlbumGrid();
    refreshTrackTable();
    m_loadedPanelArtist = m_currentArtist;
    m_loadedPanelAlbumFilter = albumFilterKey(m_selectedAlbumTitles);
    m_loadedPanelSource = m_librarySource;
    saveExplorerState();
}

void MainWindow::refreshAlbumGrid(bool freshLoad)
{
    if (m_currentArtist.isEmpty()) return;
    const auto source = m_librarySource;
    const QString artist = m_currentArtist;
    const QString musicDir = mpdMusicDirectory();
    const bool guessed = guessedPlaceholdersEnabled();
    const auto loaded = [this, source, artist, freshLoad](QVector<Album> albums) {
        if (source != m_librarySource || artist != m_currentArtist) return;
        m_albumFailureBanner->clearError();
        m_confirmedAlbumsArtist = artist;
        m_confirmedAlbumsSource = source;
        m_ratingSyncController->applyOptimisticReleaseRatings(albums);
        const bool sameSummaries = browsingLocalCatalogue() && m_visibleAlbums == albums;
        m_visibleAlbums = albums;
        m_albumGrid->setSelectedAlbumTitle(m_selectedAlbumTitle);
        m_albumGrid->setAlbums(albums, freshLoad);
        if (m_musicExplorerView) {
            m_musicExplorerView->setAlbums(albums);
            if (sameSummaries) m_musicExplorerView->refreshExpandedTracks();
            const bool revealHere = m_pendingRevealMusicExplorer
                && !m_pendingRevealPath.isEmpty()
                && m_pendingRevealArtist == artist
                && !m_pendingRevealAlbum.isEmpty()
                && std::ranges::any_of(albums, [this](const Album &album) {
                       return album.selectionKey() == m_pendingRevealAlbum;
                   });
            if (revealHere) {
                m_musicExplorerView->selectAlbumTitle(m_pendingRevealAlbum, true);
                if (m_musicExplorerView->selectTrackByKey(m_pendingRevealTrackKey.isEmpty() ? m_pendingRevealPath : m_pendingRevealTrackKey)) {
                    m_pendingRevealPath.clear();
                }
            }
        }
        if (m_panelSearch) m_panelSearch->refreshPanel(MainPanelId::Albums);
    };
    if (browsingLocalCatalogue()) {
        readLocalCatalogue(m_albumRequests, {LibraryReader::CatalogueQuery::Page::Albums, artist},
            [loaded](auto rows) { loaded(std::move(rows.albums)); });
    } else {
        readLibrary(m_albumRequests, [source, artist, musicDir, guessed](LibraryReader::Stores &stores) {
            stores.library.setGuessedPlaceholdersVisible(guessed);
            return source == LibrarySource::Mpd ? stores.mpdAlbumsForArtist(artist, musicDir) : stores.library.albumsForArtist(artist);
        }, loaded);
    }
}



void MainWindow::refreshTrackTable()
{
    if (m_currentArtist.isEmpty()) return;
    const auto source = m_librarySource;
    const QString artist = m_currentArtist;
    const QStringList albums = m_selectedAlbumTitles;
    const QString musicDir = mpdMusicDirectory();
    const bool guessed = guessedPlaceholdersEnabled();
    if (browsingLocalCatalogue()
        && (m_loadedPanelArtist != artist || m_loadedPanelAlbumFilter != albumFilterKey(albums))) {
        m_trackTable->setTracks({});
    }
    const auto loaded = [this, source, artist, albums](QVector<Track> tracks) {
        if (source != m_librarySource || artist != m_currentArtist || albums != m_selectedAlbumTitles) return;
        m_trackFailureBanner->clearError();
        m_confirmedTracksArtist = artist;
        m_confirmedTracksAlbumFilter = albumFilterKey(albums);
        m_confirmedTracksSource = source;
        m_ratingSyncController->applyOptimisticRatings(tracks);
        if (!browsingLocalCatalogue()) loadTrackAnnotations(tracks, m_trackRequests);
        m_trackTable->setTracks(tracks);
        const bool revealHere = !m_pendingRevealMusicExplorer
            && !m_pendingRevealPath.isEmpty()
            && m_pendingRevealArtist == artist
            && (m_pendingRevealAlbum.isEmpty() || albums.contains(m_pendingRevealAlbum));
        if (revealHere && m_trackTable->selectTrackByKey(m_pendingRevealTrackKey.isEmpty() ? m_pendingRevealPath : m_pendingRevealTrackKey)) {
            m_pendingRevealPath.clear();
        }
        if (m_panelSearch) m_panelSearch->refreshPanel(MainPanelId::Tracks);
        if (m_musicExplorerView && !browsingLocalCatalogue()) m_musicExplorerView->refreshExpandedTracks();
    };
    if (browsingLocalCatalogue()) {
        readLocalCatalogue(m_trackRequests, {LibraryReader::CatalogueQuery::Page::Tracks, artist, albums},
            [loaded](auto rows) { loaded(std::move(rows.tracks)); });
    } else {
        readLibrary(m_trackRequests, [source, artist, albums, musicDir, guessed](LibraryReader::Stores &stores) {
            stores.library.setGuessedPlaceholdersVisible(guessed);
            return source == LibrarySource::Mpd ? stores.mpdTracksForArtist(artist, musicDir, albums) : stores.library.tracksForArtist(artist, albums);
        }, loaded);
    }
}

void MainWindow::applyTrackRating(const Track &track, int rating, const QString &source)
{
    m_ratingSyncController->applyTrackRating(track, rating, source);
}

void MainWindow::startRatingTagSync(const QVector<Track> &t, int s) { m_ratingSyncController->startRatingTagSync(t, s); }
void MainWindow::schedulePendingRatingTagSync() { m_ratingSyncController->schedulePendingRatingTagSync(); }
void MainWindow::syncCurrentTrackRatingTags() { m_ratingSyncController->syncCurrentTrackRatingTags(); }
void MainWindow::syncCurrentArtistRatingTags() { m_ratingSyncController->syncCurrentArtistRatingTags(); }
void MainWindow::syncAllSavedRatingTags() { m_ratingSyncController->syncAllSavedRatingTags(); }
void MainWindow::retryPendingRatingTags() { m_ratingSyncController->retryPendingRatingTags(); }
void MainWindow::applyAlbumRating(const QString &artist, const QString &album, int rating)
{
    if (browsingLocalCatalogue()) return m_ratingSyncController->applyReleaseRating(album, rating);
    m_ratingSyncController->applyAlbumRating(artist, album, rating);
}

void MainWindow::loadViewSettings() { m_viewStatePersistence->loadViewSettings(); }
void MainWindow::saveTrackTableViewSettings() { m_viewStatePersistence->saveTrackTableViewSettings(); }
void MainWindow::saveAlbumGridViewSettings() { m_viewStatePersistence->saveAlbumGridViewSettings(); }
void MainWindow::saveMusicExplorerAlbumGridViewSettings() { m_viewStatePersistence->saveMusicExplorerAlbumGridViewSettings(); }
void MainWindow::saveArtistSidebarViewSettings() { m_viewStatePersistence->saveArtistSidebarViewSettings(); }
void MainWindow::saveRightSidebarViewSettings() { m_viewStatePersistence->saveRightSidebarViewSettings(); }
void MainWindow::saveQueueScreenViewSettings() { m_viewStatePersistence->saveQueueScreenViewSettings(); }
void MainWindow::savePlaylistViewSettings() { m_viewStatePersistence->savePlaylistViewSettings(); }
void MainWindow::saveMainWindowViewSettings(bool capture) { m_viewStatePersistence->saveMainWindowViewSettings(capture); }
void MainWindow::saveAllViewSettings() { m_viewStatePersistence->saveAllViewSettings(); }

void MainWindow::resetViewPreferences()
{
    const QStringList keys = {
        QStringLiteral("trackTable.view"),
        QStringLiteral("rightSidebar.view"),
        QStringLiteral("queueScreen.view"),
        QStringLiteral("playlistView.view"),
        QStringLiteral("albumGrid.view"),
        QStringLiteral("artistSidebar.view"),
        QStringLiteral("mainWindow.view"),
        QStringLiteral("tables.view"),
        QStringLiteral("playerBar.view"),
        QStringLiteral("fileExplorer.keyBindingProfile"),
        QStringLiteral("fileExplorer.showKeyHints"),
        QStringLiteral("fileExplorer.showUnsupported"),
        QStringLiteral("fileExplorer.startDirectory"),
        QStringLiteral("fileExplorer.rowHeight"),
        QStringLiteral("fileExplorer.sortField"),
        QStringLiteral("fileExplorer.sortDescending"),
        QStringLiteral("fileExplorer.sortReverseGroups"),
        QStringLiteral("queueScreen.keyBindingProfile"),
        QStringLiteral("queueScreen.keyBindingOverrides"),
        QStringLiteral("navigation.keyBindingOverrides"),
        QStringLiteral("ui.showTabBar"),
        QStringLiteral("ui.tabBarConfig"),
        QStringLiteral("mainPanel.keyBindingProfile"),
        QStringLiteral("mainPanel.keyBindingOverrides"),
        QStringLiteral("fileExplorer.keyBindingOverrides"),
        QStringLiteral("mainPanel.focusOrder"),
        QStringLiteral("mainPanel.activePanel"),
        QStringLiteral("mainPanel.scrollPadding"),
    };
    for (const QString &key : keys) {
        m_state->removeSetting(key);
    }

    m_trackTable->resetViewSettings();
    if (m_musicExplorerView != nullptr) {
        m_musicExplorerView->applyTrackTableViewSettingsJson(m_trackTable->viewSettingsJson());
    }
    m_albumGrid->resetViewSettings();
    if (m_musicExplorerView != nullptr) {
        m_musicExplorerView->applyAlbumGridViewSettingsJson(m_albumGrid->viewSettingsJson());
    }
    m_artistSidebar->resetViewSettings();
    m_rightSidebar->resetViewSettings();
    if (m_queueScreen != nullptr) {
        m_queueScreen->resetViewSettings();
    }
    if (m_playlistView != nullptr) {
        m_playlistView->resetViewSettings();
    }

    m_rootSplitter->setSizes({197, 1296, 298});
    m_centerSplitter->setSizes({540, 430});
    m_playerBar->setCompactMenu(false);
    m_playerBar->setTrackInfoPaneVisible(true);
    m_playerBar->setTabBarVisible(true);
    if (m_navBar) {
        m_navBar->setTabConfig(NavigationBar::defaultTabOrder(), {});
        m_navBar->setVisible(true);
    }
    rebuildNavigationShortcuts();
    m_playerBar->setListUnsupportedFiles(false);

    const QString explorerProfile = defaultKeyBindingProfiles().isEmpty()
        ? QStringLiteral("vim")
        : defaultKeyBindingProfiles().first().name;
    if (m_libraryFileExplorer != nullptr) {
        m_libraryFileExplorer->setKeyBindingOverrides({});
        m_libraryFileExplorer->setKeyBindingProfileName(explorerProfile);
        m_libraryFileExplorer->setKeyHintBarVisible(false);
        m_libraryFileExplorer->setShowUnsupportedFiles(false);
        m_libraryFileExplorer->setRowHeight(18);
        m_libraryFileExplorer->setSort(MusicSort::SortField::FileName, false, false);
    }
    if (m_freeRoamFileExplorer != nullptr) {
        m_freeRoamFileExplorer->setKeyBindingOverrides({});
        m_freeRoamFileExplorer->setKeyBindingProfileName(explorerProfile);
        m_freeRoamFileExplorer->setKeyHintBarVisible(false);
        m_freeRoamFileExplorer->setShowUnsupportedFiles(false);
        m_freeRoamFileExplorer->setStartDirectory(QString());
        m_freeRoamFileExplorer->setRowHeight(18);
        m_freeRoamFileExplorer->setSort(MusicSort::SortField::FileName, false, false);
    }

    if (m_queueScreen != nullptr) {
        m_queueScreen->setKeyBindingProfileName(defaultQueueKeyBindingProfileName());
        m_queueScreen->setKeyBindingOverrides({});
    }
    if (m_panelSearch != nullptr) {
        m_panelSearch->setKeyBindingProfileName(defaultMainPanelKeyBindingProfileName());
        m_panelSearch->setKeyBindingOverrides({});
        m_panelSearch->setFocusOrder(defaultMainPanelFocusOrder());
        m_panelSearch->setActivePanel(MainPanelId::Artists, false);
    }
    const int defaultScrollPadding = TableNavigationScroll::kDefaultPaddingRows;
    m_rightSidebar->setNavigationScrollPadding(defaultScrollPadding);
    if (m_queueScreen != nullptr) {
        m_queueScreen->setNavigationScrollPadding(defaultScrollPadding);
    }
    m_artistSidebar->setNavigationScrollPadding(defaultScrollPadding);
    m_trackTable->setNavigationScrollPadding(defaultScrollPadding);

    saveAllViewSettings();
    statusBar()->showMessage(QStringLiteral("View preferences reset to defaults"), 4000);
}

void MainWindow::resetPanelOrder()
{
    if (m_panelSearch == nullptr) {
        return;
    }
    m_panelSearch->setFocusOrder(defaultMainPanelFocusOrder());
    m_state->removeSetting(QStringLiteral("mainPanel.focusOrder"));
    statusBar()->showMessage(QStringLiteral("Panel order reset to Artist > Album > Track > Queue"), 4000);
}

void MainWindow::openPanelOrderDialog()
{
    if (m_panelSearch == nullptr) {
        return;
    }
    PanelOrderDialog dialog(m_panelSearch->focusOrder(), this);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    m_panelSearch->setFocusOrder(dialog.resultOrder());
    m_state->setSetting(QStringLiteral("mainPanel.focusOrder"),
                        QString::fromUtf8(QJsonDocument(mainPanelFocusOrderToJson(m_panelSearch->focusOrder())).toJson(QJsonDocument::Compact)));
}

void MainWindow::applyTabBarVisible(bool visible)
{
    if (m_navBar) m_navBar->setVisible(visible);
    if (m_playerBar) m_playerBar->setTabBarVisible(visible);
    if (m_state) m_state->setSetting(QStringLiteral("ui.showTabBar"), visible ? QStringLiteral("true") : QStringLiteral("false"));
}

void MainWindow::openCustomizeTabBarDialog()
{
    if (!m_navBar) return;
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Customize tabs"));
    dialog.resize(360, 340);

    auto *layout = new QVBoxLayout(&dialog);
    auto *hint = new QLabel(
        QStringLiteral("Drag tabs to reorder the main tab bar, and uncheck tabs to hide them. "
                       "Keyboard shortcuts stay bound independently under Settings > Keybinds."),
        &dialog);
    hint->setWordWrap(true);
    layout->addWidget(hint);

    auto *list = new QListWidget(&dialog);
    list->setDragDropMode(QAbstractItemView::InternalMove);
    list->setSelectionMode(QAbstractItemView::SingleSelection);
    layout->addWidget(list, 1);

    const auto populate = [list](const QStringList &order, const QSet<QString> &hidden) {
        list->clear();
        for (const QString &id : order) {
            auto *item = new QListWidgetItem(NavigationBar::tabLabel(id), list);
            item->setData(Qt::UserRole, id);
            item->setFlags((item->flags() | Qt::ItemIsUserCheckable | Qt::ItemIsDragEnabled)
                           & ~Qt::ItemIsDropEnabled);
            item->setCheckState(hidden.contains(id) ? Qt::Unchecked : Qt::Checked);
        }
    };
    populate(m_navBar->tabOrder(), m_navBar->hiddenTabs());

    auto *buttons = new QDialogButtonBox(
        QDialogButtonBox::RestoreDefaults | QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    connect(buttons->button(QDialogButtonBox::RestoreDefaults), &QPushButton::clicked, &dialog, [populate] {
        populate(NavigationBar::defaultTabOrder(), {});
    });
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);

    if (dialog.exec() != QDialog::Accepted) return;

    QStringList order;
    QSet<QString> hidden;
    for (int i = 0; i < list->count(); ++i) {
        const auto *item = list->item(i);
        const QString id = item->data(Qt::UserRole).toString();
        order.append(id);
        if (item->checkState() != Qt::Checked) hidden.insert(id);
    }
    m_navBar->setTabConfig(order, hidden);
    if (m_state) m_state->setSetting(QStringLiteral("ui.tabBarConfig"), m_navBar->tabConfigJson());
}

void MainWindow::rebuildNavigationShortcuts()
{
    for (QShortcut *sc : m_navigationShortcuts) {
        if (sc) sc->deleteLater();
    }
    m_navigationShortcuts.clear();

    const KeyBindingScope *scope = keyBindingScope(QString::fromLatin1(KeyBindingScopeId::Navigation));
    if (!scope) return;

    const KeyBindingOverrides overrides = m_state
        ? savedKeyBindingOverrides(KeyBindingScopeId::Navigation)
        : KeyBindingOverrides{};
    const KeyBindingMap bindings = applyKeyBindingOverrides(presetBindings(*scope, scope->defaultPreset), overrides);

    for (auto it = bindings.cbegin(); it != bindings.cend(); ++it) {
        const QKeySequence seq = it.key();
        const QString actionId = it.value();
        if (seq.isEmpty() || actionId.isEmpty()) continue;
        auto *sc = new QShortcut(seq, this);
        const bool blocksLineEdit = isTextKey(seq);
        connect(sc, &QShortcut::activated, this, [this, actionId, blocksLineEdit]() {
            if (blocksLineEdit && qobject_cast<QLineEdit *>(QApplication::focusWidget()) != nullptr) {
                return;
            }
            triggerNavigationAction(actionId);
        });
        m_navigationShortcuts.append(sc);
    }
}

void MainWindow::triggerNavigationAction(const QString &actionId)
{
    using namespace NavigationAction;
    if (actionId == QLatin1String(OpenQueue)) {
        if (m_mainView == MainView::Queue) {
            ensureQueueScreen()->revealCurrentPlaying();
        } else {
            switchMainView(MainView::Queue);
        }
        return;
    }
    if (actionId == QLatin1String(OpenLibrary)) {
        switchMainView(m_mainView == MainView::LibraryPanels ? MainView::LibraryMusicExplorer : MainView::LibraryPanels);
        return;
    }
    if (actionId == QLatin1String(OpenPlaylists)) {
        switchMainView(MainView::Playlist);
        return;
    }
    if (actionId == QLatin1String(OpenSearch)) {
        if (m_mainView == MainView::Search) {
            ensureSearchView()->forceRefresh();
        } else {
            switchMainView(MainView::Search);
        }
        return;
    }
    if (actionId == QLatin1String(OpenFiles)) {
        toggleFileExplorerView();
        return;
    }
    if (actionId == QLatin1String(OpenHistory)) {
        showListeningHistory();
        return;
    }
    if (actionId == QLatin1String(OpenExtensions)) {
        const QString preferredId = m_catalogueView ? m_catalogueView->activeExtensionId() : QString();
        const ExtensionStatus *chosen = nullptr;
        for (const auto &ext : m_extensions) {
            if (extensionCanInvokeActions(ext.state)
                && ext.granted.contains(ExtensionCatalogue::capability)
                && !ext.destinations.isEmpty()) {
                if (!preferredId.isEmpty() && ext.id == preferredId) {
                    chosen = &ext;
                    break;
                }
                if (!chosen) chosen = &ext;
            }
        }
        if (chosen) {
            openCatalogue(chosen->id, QString());
        }
        return;
    }
    if (const QString extId = navigationExtensionIdFromAction(actionId); !extId.isEmpty()) {
        for (const auto &ext : m_extensions) {
            if (ext.id == extId
                && extensionCanInvokeActions(ext.state)
                && ext.granted.contains(ExtensionCatalogue::capability)
                && !ext.destinations.isEmpty()) {
                openCatalogue(ext.id, QString());
                return;
            }
        }
    }
}

QueueScreen *MainWindow::ensureQueueScreen()
{
    if (m_queueScreen != nullptr) {
        return m_queueScreen;
    }

    m_queueScreen = new QueueScreen(m_mainStack);
    m_queueScreen->setQueueStore(m_queueStore);
    m_queueScreen->setPickReasonResolver([this](const QString &path) {
        return m_pickReasons.value(path);
    });
    m_queueScreen->setTrackFlagResolver([this](const Track &track, const QString &flag) {
        return cachedTrackFlag(track, flag);
    });
    m_queueScreen->applyViewSettingsJson(m_state->setting(QStringLiteral("queueScreen.view")));
    m_queueScreen->setKeyBindingProfileName(m_state->setting(QStringLiteral("queueScreen.keyBindingProfile"),
                                                             defaultQueueKeyBindingProfileName()));
    m_queueScreen->setKeyBindingOverrides(savedKeyBindingOverrides(KeyBindingScopeId::Queue));
    const int mainPanelScrollPadding = std::clamp(m_state->setting(QStringLiteral("mainPanel.scrollPadding"),
                                                                   QString::number(TableNavigationScroll::kDefaultPaddingRows)).toInt(),
                                                  0, 20);
    m_queueScreen->setNavigationScrollPadding(mainPanelScrollPadding);
    m_queueScreen->setQueueIsPlaylistSourced(queueIsPlaylistSourced());
    m_queueScreen->setPlaylistDiffStatus(queueIsPlaylistSourced(),
                                         m_queueSnapshotStore->sourceName(),
                                         m_queueSnapshotStore->playlistDiffAdded(),
                                         m_queueSnapshotStore->playlistDiffRemoved(),
                                         m_queueSnapshotStore->playlistDiffMoved(),
                                         m_queueSnapshotStore->playlistDiffEphemeral(),
                                         m_queueSnapshotStore->playlistLiveMirror());
    m_queueScreen->setRadioActive(m_player->radioActive());
    if (m_activeExtensionRadio.has_value()) {
        m_queueScreen->setExtensionRadioState(
            true, m_activeExtensionRadio->title, m_activeExtensionRadio->chips,
            !m_activeExtensionRadio->nextCursor.isEmpty());
    }
    m_queueScreen->setArtworkCache(m_artworkCache);
    m_queueScreen->setExtensionArtworkFetcher([this](const Track &track, std::function<void(QImage)> done) {
        fetchExtensionTrackThumbnail(track, std::move(done));
    });

    connect(m_queueScreen, &QueueScreen::queueCommandRequested, this, [this](CoreCommand command) { m_core->post(std::move(command)); });
    connect(m_queueScreen, &QueueScreen::loadMoreRequested, this, &MainWindow::requestMoreQueueTracks);
    m_queueScreen->setAutoplayEnabled(m_queueAutoplay);
    connect(m_queueScreen, &QueueScreen::autoplayToggled, this, [this](bool enabled) {
        setQueueAutoplay(enabled, /*fromUi=*/true);
    });
    updateQueueLoadMoreState();
    connect(m_queueScreen, &QueueScreen::queueTrackActivated, this, [this](int index) {
        playQueueIndex(index, /*notifyScrobbler=*/true, /*startPaused=*/false, /*explicitJump=*/true);
    });
    for (auto *table : m_queueScreen->findChildren<QueueTable *>()) {
        table->setServiceRouting(m_core->serviceRouting());
        connect(table, &QueueTable::personalMenuRequested, m_ratingSyncController, &RatingSyncController::appendTrackPersonalMenu);
    }
    connect(m_queueScreen, &QueueScreen::queueTrackRatingChanged, this, [this](const Track &track, int rating) {
        applyTrackRating(track, rating, QStringLiteral("queue"));
    });
    connect(m_queueScreen, &QueueScreen::queueRowsMoveRequested, this, &MainWindow::moveQueueRows);
    connect(m_queueScreen, &QueueScreen::queueRowsRemoveRequested, this, &MainWindow::removeQueueRows);
    connect(m_queueScreen, &QueueScreen::removeAllMissingTracksRequested, this, &MainWindow::removeMissingTracks);
    connect(m_queueScreen, &QueueScreen::queueClearRequested, this, &MainWindow::clearQueue);
    connect(m_queueScreen, &QueueScreen::clearPlayNextPriorityRequested, this, &MainWindow::clearPlayNextPriority);
    connect(m_queueScreen, &QueueScreen::findFileRequested, this, &MainWindow::findTrackFile);
    connect(m_queueScreen, &QueueScreen::propertiesRequested, this, &MainWindow::showTrackProperties);
    connect(m_queueScreen, &QueueScreen::startRadioRequested, this, &MainWindow::startRadioFromTracks);
    connect(m_queueScreen, &QueueScreen::trackFlagChanged, this, &MainWindow::applyTrackFlag);
    connect(m_queueScreen, &QueueScreen::addToPlaylistRequested, this, &MainWindow::openAddToPlaylistDialog);
    connect(m_queueScreen, &QueueScreen::saveQueueAsRequested, this, &MainWindow::saveCurrentQueueAs);
    connect(m_queueScreen, &QueueScreen::restorePreviousQueueRequested, this, &MainWindow::restorePreviousQueue);
    connect(m_queueScreen, &QueueScreen::refreshRadioPicksBelowRequested,
            this, [this](int row) { CoreCommand command; command.kind = CoreCommand::Kind::RefreshRadioPicks; command.row = m_queueStore->rowRef(row); m_core->post(command); });
    connect(m_queueScreen, &QueueScreen::unlinkQueueFromPlaylistRequested, this, &MainWindow::unlinkQueueFromPlaylist);
    connect(m_queueScreen, &QueueScreen::reviewPlaylistDiffRequested, this, &MainWindow::openQueuePlaylistDiffDialog);
    connect(m_queueScreen, &QueueScreen::playlistLiveMirrorToggled, this, [this](bool enabled) {
        m_queueSnapshotStore->setPlaylistLiveMirror(enabled);
        statusBar()->showMessage(enabled
            ? QStringLiteral("Playlist Live Mirror enabled")
            : QStringLiteral("Playlist Staged Sync enabled (review edits before applying)"), 3000);
    });
    connect(m_queueScreen, &QueueScreen::startExtensionRadioRequested, this, &MainWindow::startExtensionRadioFromTrack);
    connect(m_queueScreen, &QueueScreen::extensionTrackFeedbackRequested, this, &MainWindow::sendExtensionTrackFeedback);
    connect(m_queueScreen, &QueueScreen::openExtensionAlbumRequested, this,
            [this](const Track &track) {
        openExtensionTrackDetail(track, ExtensionCatalogue::SubjectKind::Release);
    });
    connect(m_queueScreen, &QueueScreen::openExtensionArtistRequested, this,
            [this](const Track &track) {
        openExtensionTrackDetail(track, ExtensionCatalogue::SubjectKind::Artist);
    });
    connect(m_queueScreen, &QueueScreen::extensionRadioChipSelected, this, &MainWindow::tuneActiveExtensionRadio);
    connect(m_queueScreen, &QueueScreen::extensionRadioNextRequested, this, &MainWindow::loadMoreExtensionRadio);
    connect(m_queueScreen, &QueueScreen::extensionRadioDismissed, this, &MainWindow::dismissActiveExtensionRadio);
    refreshExtensionQueueCapabilities();
    connect(m_queueScreen, &QueueScreen::trackLibraryRequested, this, &MainWindow::revealTrackInLibrary);
    connect(m_queueScreen, &QueueScreen::viewSettingsChanged, this, &MainWindow::saveQueueScreenViewSettings);
    connect(m_queueScreen, &QueueScreen::annotationRetryRequested, this, [this]() {
        loadTrackAnnotations(m_core->snapshot().queue.tracks, m_queueAnnotationRequests);
    });
    if (m_queueAnnotationError.has_value()) {
        m_queueScreen->setAnnotationLoadError(*m_queueAnnotationError, m_queueAnnotationErrorRefresh);
    }

    m_mainStack->addWidget(m_queueScreen);
    return m_queueScreen;
}

SearchView *MainWindow::ensureSearchView()
{
    if (m_searchView != nullptr) {
        return m_searchView;
    }

    m_searchView = new SearchView(m_mainStack, m_core->environment().localCatalogue);
    m_searchView->setRankConfig(Search::RankConfig::fromJsonString(m_librarySettings->setting(QStringLiteral("search.ranking"))));
    m_searchView->setQueueIsPlaylistSourced(queueIsPlaylistSourced());
    m_searchView->setTrackFlagResolver([this](const Track &track, const QString &flag) {
        return cachedTrackFlag(track, flag);
    });
    connect(m_searchView, &SearchView::resultPathsLoaded, this, [this](const QStringList &paths) {
        loadTrackAnnotationsForPaths(paths, m_searchView);
    });
    connect(m_searchView, &SearchView::annotationRetryRequested, this, [this]() {
        if (m_searchView != nullptr) {
            loadTrackAnnotationsForPaths(m_searchView->resultPaths(), m_searchView);
        }
    });

    connect(m_searchView, &SearchView::addToQueueRequested, this, [this](const QVector<Track> &tracks) {
        enqueueTracksFromMenu(tracks, QueueAddMode::Append, false);
    });
    connect(m_searchView, &SearchView::playNextRequested, this, [this](const QVector<Track> &tracks) {
        enqueueTracksFromMenu(tracks, QueueAddMode::PlayNext, false);
    });
    connect(m_searchView, &SearchView::addToQueueTemporaryRequested, this, [this](const QVector<Track> &tracks) {
        enqueueTracksFromMenu(tracks, QueueAddMode::Append, true);
    });
    connect(m_searchView, &SearchView::playNextTemporaryRequested, this, [this](const QVector<Track> &tracks) {
        enqueueTracksFromMenu(tracks, QueueAddMode::PlayNext, true);
    });
    connect(m_searchView, &SearchView::playNowRequested, this, [this](const QVector<Track> &tracks) {
        if (tracks.isEmpty()) return;
        validateCatalogueTracks(tracks, [this](QVector<Track> current) {
            m_core->post([current = std::move(current)](AppCore &core) {
                const int start = static_cast<int>(core.player()->queue().size());
                core.player()->appendTracks(current);
                core.player()->playAt(start);
            });
        });
    });
    connect(m_searchView, &SearchView::semanticSearchRequested, this, &MainWindow::openSemanticSearchDialog);
    connect(m_searchView, &SearchView::findInLibraryRequested, this, [this](const Track &track) {
        validateCatalogueTracks({track}, [this](const QVector<Track> &current) {
            const auto &selected = current.front();
            if (selected.localFile && (!selected.localCatalogue || !browsingLocalCatalogue())) {
                switchMainView(MainView::LibraryFileExplorer);
                ensureLibraryFileExplorer()->revealFile(selected.path);
            } else {
                revealTrackInLibrary(selected);
            }
        });
    });
    connect(m_searchView, &SearchView::findFileRequested, this, &MainWindow::findTrackFile);
    connect(m_searchView, &SearchView::propertiesRequested, this, &MainWindow::showTrackProperties);
    connect(m_searchView, &SearchView::addToPlaylistRequested, this, &MainWindow::openAddToPlaylistDialog);
    connect(m_searchView, &SearchView::searchRankingRequested, this, &MainWindow::configureSearchRanking);
    connect(m_searchView, &SearchView::startRadioRequested, this, &MainWindow::startRadioFromTracks);
    connect(m_searchView, &SearchView::personalMenuRequested,
        m_ratingSyncController, &RatingSyncController::appendTrackPersonalMenu);
    connect(m_searchView, &SearchView::trackRatingChanged, this, [this](const Track &track, int rating) {
        applyTrackRating(track, rating, QStringLiteral("search"));
    });
    connect(m_searchView, &SearchView::trackFlagChanged, this, &MainWindow::applyTrackFlag);

    m_mainStack->addWidget(m_searchView);
    return m_searchView;
}

void MainWindow::ensureFileExplorers()
{
    if (m_libraryFileExplorer != nullptr && m_freeRoamFileExplorer != nullptr) {
        return;
    }

    m_libraryFileExplorer = new FileExplorerView(m_mainStack);
    m_libraryFileExplorer->setMode(FileExplorerMode::Library);
    m_libraryFileExplorer->setModeTitle(QStringLiteral("Library Explorer"));
    m_libraryFileExplorer->setQueueIsPlaylistSourced(queueIsPlaylistSourced());

    m_freeRoamFileExplorer = new FileExplorerView(m_mainStack);
    m_freeRoamFileExplorer->setMode(FileExplorerMode::FreeRoam);
    m_freeRoamFileExplorer->setRootPath(m_freeRoamDirectory.isEmpty() ? QDir::homePath() : m_freeRoamDirectory);
    m_freeRoamFileExplorer->setModeTitle(QStringLiteral("File System Explorer"));
    m_freeRoamFileExplorer->setQueueIsPlaylistSourced(queueIsPlaylistSourced());

    m_libraryFileExplorer->setLibraryReader(m_libraryReader);
    m_freeRoamFileExplorer->setLibraryReader(m_libraryReader);
    for (auto *explorer : {m_libraryFileExplorer, m_freeRoamFileExplorer}) {
        explorer->setIsolatedRatings(m_core->environment().isolatedRatings);
        connect(explorer, &FileExplorerView::personalMenuRequested,
            m_ratingSyncController, &RatingSyncController::appendTrackPersonalMenu);
        connect(explorer, &FileExplorerView::fileRatingReviewRequested,
            m_ratingSyncController, &RatingSyncController::reviewFileRatings);
    }

    const KeyBindingOverrides explorerOverrides = savedKeyBindingOverrides(KeyBindingScopeId::Explorer);
    m_libraryFileExplorer->setKeyBindingOverrides(explorerOverrides);
    m_freeRoamFileExplorer->setKeyBindingOverrides(explorerOverrides);
    const QString keyProfile = m_state->setting(QStringLiteral("fileExplorer.keyBindingProfile"));
    if (!keyProfile.isEmpty()) {
        m_libraryFileExplorer->setKeyBindingProfileName(keyProfile);
        m_freeRoamFileExplorer->setKeyBindingProfileName(keyProfile);
    }
    const bool hintsVisible = m_state->setting(QStringLiteral("fileExplorer.showKeyHints")) == QStringLiteral("true");
    m_libraryFileExplorer->setKeyHintBarVisible(hintsVisible);
    m_freeRoamFileExplorer->setKeyHintBarVisible(hintsVisible);

    const bool showUnsupported = m_state->setting(QStringLiteral("fileExplorer.showUnsupported")) == QStringLiteral("true");
    m_libraryFileExplorer->setShowUnsupportedFiles(showUnsupported);
    m_freeRoamFileExplorer->setShowUnsupportedFiles(showUnsupported);
    m_freeRoamFileExplorer->setStartDirectory(m_state->setting(QStringLiteral("fileExplorer.startDirectory")));

    const int explorerRowHeight = m_state->setting(QStringLiteral("fileExplorer.rowHeight")).toInt();
    if (explorerRowHeight > 0) {
        m_libraryFileExplorer->setRowHeight(explorerRowHeight);
        m_freeRoamFileExplorer->setRowHeight(explorerRowHeight);
    }

    const MusicSort::SortField explorerSortField = MusicSort::sortFieldFromString(
        m_state->setting(QStringLiteral("fileExplorer.sortField")), MusicSort::SortField::FileName);
    const bool explorerSortDesc = m_state->setting(QStringLiteral("fileExplorer.sortDescending")) == QStringLiteral("true");
    const bool explorerSortReverseGroups = m_state->setting(QStringLiteral("fileExplorer.sortReverseGroups")) == QStringLiteral("true");
    m_libraryFileExplorer->setSort(explorerSortField, explorerSortDesc, explorerSortReverseGroups);
    m_freeRoamFileExplorer->setSort(explorerSortField, explorerSortDesc, explorerSortReverseGroups);

    connect(m_libraryFileExplorer, &FileExplorerView::directoryRequested, this, &MainWindow::setLibraryExplorerDirectory);
    connect(m_libraryFileExplorer, &FileExplorerView::retryRequested, this, [this]() {
        refreshLibraryFileExplorer();
    });
    connect(m_libraryFileExplorer, &FileExplorerView::trackActivated, this, &MainWindow::appendAndPlayTrack);
    connect(m_libraryFileExplorer, &FileExplorerView::playAllRequested, this, [this](const QVector<Track> &tracks) {
        if (tracks.isEmpty()) return;
        cancelLibraryFilePlayback();
        const auto intent = m_playbackIntent;
        validateCatalogueTracks(tracks, [this, intent](QVector<Track> current) {
            if (intent != m_playbackIntent || current.isEmpty()) return;
            m_core->post([current = std::move(current)](AppCore &core) {
                const int start = static_cast<int>(core.player()->queue().size());
                core.player()->appendTracks(current);
                core.player()->playAt(start, true, false, /*explicitJump=*/true);
            });
        });
    });
    connect(m_libraryFileExplorer, &FileExplorerView::playNextRequested, this, [this](const QVector<Track> &tracks) {
        enqueueTracksFromMenu(tracks, QueueAddMode::PlayNext, false);
    });
    connect(m_libraryFileExplorer, &FileExplorerView::addToQueueRequested, this, [this](const QVector<Track> &tracks) {
        enqueueTracksFromMenu(tracks, QueueAddMode::Append, false);
    });
    connect(m_libraryFileExplorer, &FileExplorerView::playNextTemporaryRequested, this, [this](const QVector<Track> &tracks) {
        enqueueTracksFromMenu(tracks, QueueAddMode::PlayNext, true);
    });
    connect(m_libraryFileExplorer, &FileExplorerView::addToQueueTemporaryRequested, this, [this](const QVector<Track> &tracks) {
        enqueueTracksFromMenu(tracks, QueueAddMode::Append, true);
    });
    connect(m_libraryFileExplorer, &FileExplorerView::importDirectoryRequested, this, [this](const QString &path) {
        startScan(path);
    });
    connect(m_libraryFileExplorer, &FileExplorerView::findFileRequested, this, &MainWindow::findTrackFile);
    connect(m_libraryFileExplorer, &FileExplorerView::propertiesRequested, this, &MainWindow::showTrackProperties);
    connect(m_libraryFileExplorer, &FileExplorerView::startRadioRequested, this, &MainWindow::startRadioFromTracks);
    connect(m_libraryFileExplorer, &FileExplorerView::addToPlaylistRequested, this, &MainWindow::openAddToPlaylistDialog);
    connect(m_freeRoamFileExplorer, &FileExplorerView::directoryRequested, this, &MainWindow::setFreeRoamDirectory);
    connect(m_freeRoamFileExplorer, &FileExplorerView::trackActivated, this, &MainWindow::appendAndPlayTrack);
    connect(m_freeRoamFileExplorer, &FileExplorerView::playAllRequested, this, [this](const QVector<Track> &tracks) {
        if (tracks.isEmpty()) return;
        cancelLibraryFilePlayback();
        const auto intent = m_playbackIntent;
        validateCatalogueTracks(tracks, [this, intent](QVector<Track> current) {
            if (intent != m_playbackIntent || current.isEmpty()) return;
            m_core->post([current = std::move(current)](AppCore &core) {
                const int start = static_cast<int>(core.player()->queue().size());
                core.player()->appendTracks(current);
                core.player()->playAt(start, true, false, /*explicitJump=*/true);
            });
        });
    });
    connect(m_freeRoamFileExplorer, &FileExplorerView::playNextRequested, this, [this](const QVector<Track> &tracks) {
        enqueueTracksFromMenu(tracks, QueueAddMode::PlayNext, false);
    });
    connect(m_freeRoamFileExplorer, &FileExplorerView::addToQueueRequested, this, [this](const QVector<Track> &tracks) {
        enqueueTracksFromMenu(tracks, QueueAddMode::Append, false);
    });
    connect(m_freeRoamFileExplorer, &FileExplorerView::playNextTemporaryRequested, this, [this](const QVector<Track> &tracks) {
        enqueueTracksFromMenu(tracks, QueueAddMode::PlayNext, true);
    });
    connect(m_freeRoamFileExplorer, &FileExplorerView::addToQueueTemporaryRequested, this, [this](const QVector<Track> &tracks) {
        enqueueTracksFromMenu(tracks, QueueAddMode::Append, true);
    });
    connect(m_freeRoamFileExplorer, &FileExplorerView::importDirectoryRequested, this, [this](const QString &path) {
        startScan(path);
    });
    connect(m_freeRoamFileExplorer, &FileExplorerView::findFileRequested, this, &MainWindow::findTrackFile);
    connect(m_freeRoamFileExplorer, &FileExplorerView::propertiesRequested, this, &MainWindow::showTrackProperties);
    connect(m_freeRoamFileExplorer, &FileExplorerView::startRadioRequested, this, &MainWindow::startRadioFromTracks);
    connect(m_freeRoamFileExplorer, &FileExplorerView::addToPlaylistRequested, this, &MainWindow::openAddToPlaylistDialog);
    connect(m_libraryFileExplorer, &FileExplorerView::trackRatingChangeRequested, this, [this](const Track &track, int rating) {
        applyTrackRating(track, rating, QStringLiteral("library_file_explorer"));
    });
    connect(m_freeRoamFileExplorer, &FileExplorerView::trackRatingChangeRequested, this, [this](const Track &track, int rating) {
        applyTrackRating(track, rating, QStringLiteral("free_roam_file_explorer"));
    });

    connect(m_freeRoamFileExplorer, &FileExplorerView::startDirectoryChanged, this, [this](const QString &path) {
        m_state->setSetting(QStringLiteral("fileExplorer.startDirectory"), path);
    });
    connect(m_libraryFileExplorer, &FileExplorerView::rowHeightChanged, this, [this](int height) {
        m_freeRoamFileExplorer->setRowHeight(height);
        m_state->setSetting(QStringLiteral("fileExplorer.rowHeight"), QString::number(height));
    });
    connect(m_freeRoamFileExplorer, &FileExplorerView::rowHeightChanged, this, [this](int height) {
        m_libraryFileExplorer->setRowHeight(height);
        m_state->setSetting(QStringLiteral("fileExplorer.rowHeight"), QString::number(height));
    });
    connect(m_libraryFileExplorer, &FileExplorerView::keyBindingProfileChanged, this, [this](const QString &name) {
        m_freeRoamFileExplorer->setKeyBindingProfileName(name);
        m_state->setSetting(QStringLiteral("fileExplorer.keyBindingProfile"), name);
    });
    connect(m_freeRoamFileExplorer, &FileExplorerView::keyBindingProfileChanged, this, [this](const QString &name) {
        m_libraryFileExplorer->setKeyBindingProfileName(name);
        m_state->setSetting(QStringLiteral("fileExplorer.keyBindingProfile"), name);
    });
    connect(m_libraryFileExplorer, &FileExplorerView::keyHintVisibilityChanged, this, [this](bool visible) {
        m_freeRoamFileExplorer->setKeyHintBarVisible(visible);
        m_state->setSetting(QStringLiteral("fileExplorer.showKeyHints"), visible ? QStringLiteral("true") : QStringLiteral("false"));
    });
    connect(m_freeRoamFileExplorer, &FileExplorerView::keyHintVisibilityChanged, this, [this](bool visible) {
        m_libraryFileExplorer->setKeyHintBarVisible(visible);
        m_state->setSetting(QStringLiteral("fileExplorer.showKeyHints"), visible ? QStringLiteral("true") : QStringLiteral("false"));
    });
    auto persistExplorerSort = [this](const QString &field, bool descending, bool reverseGroups) {
        m_state->setSetting(QStringLiteral("fileExplorer.sortField"), field);
        m_state->setSetting(QStringLiteral("fileExplorer.sortDescending"), descending ? QStringLiteral("true") : QStringLiteral("false"));
        m_state->setSetting(QStringLiteral("fileExplorer.sortReverseGroups"), reverseGroups ? QStringLiteral("true") : QStringLiteral("false"));
    };
    connect(m_libraryFileExplorer, &FileExplorerView::sortChanged, this, [this, persistExplorerSort](const QString &field, bool descending, bool reverseGroups) {
        m_freeRoamFileExplorer->setSort(MusicSort::sortFieldFromString(field, MusicSort::SortField::FileName), descending, reverseGroups);
        persistExplorerSort(field, descending, reverseGroups);
    });
    connect(m_freeRoamFileExplorer, &FileExplorerView::sortChanged, this, [this, persistExplorerSort](const QString &field, bool descending, bool reverseGroups) {
        m_libraryFileExplorer->setSort(MusicSort::sortFieldFromString(field, MusicSort::SortField::FileName), descending, reverseGroups);
        persistExplorerSort(field, descending, reverseGroups);
    });

    m_mainStack->addWidget(m_libraryFileExplorer);
    m_mainStack->addWidget(m_freeRoamFileExplorer);
}

FileExplorerView *MainWindow::ensureLibraryFileExplorer()
{
    ensureFileExplorers();
    return m_libraryFileExplorer;
}

FileExplorerView *MainWindow::ensureFreeRoamFileExplorer()
{
    ensureFileExplorers();
    return m_freeRoamFileExplorer;
}

MusicExplorerView *MainWindow::ensureMusicExplorerView()
{
    if (m_musicExplorerView != nullptr) {
        return m_musicExplorerView;
    }

    m_musicExplorerView = new MusicExplorerView(m_libraryCenterStack);
    m_musicExplorerView->setArtworkCache(m_artworkCache);
    m_musicExplorerView->setQueueIsPlaylistSourced(queueIsPlaylistSourced());
    m_musicExplorerView->setTrackFlagResolver([this](const Track &track, const QString &flag) -> std::optional<bool> {
        if (track.localCatalogue) {
            return std::nullopt;
        }
        return cachedTrackFlag(track, flag);
    });
    m_musicExplorerView->applyAlbumGridViewSettingsJson(m_albumGrid->viewSettingsJson());
    m_musicExplorerView->applyTrackTableViewSettingsJson(m_state->setting(QStringLiteral("trackTable.view")));
    m_musicExplorerView->setTrackResultProvider(
        [this](const Album &album, QObject *context, std::function<void(Async::Result<QVector<Track>>)> done) {
            const QString artist = album.albumArtistName.isEmpty() ? m_currentArtist : album.albumArtistName;
            const QString title = album.title;
            const bool mpd = m_librarySource == LibrarySource::Mpd;
            const QString musicDir = mpdMusicDirectory();
            const auto key = album.selectionKey();
            const auto artistKey = album.browseId.isEmpty() ? artist : m_currentArtist;
            const auto finishOk = [this, key, artistKey, context](
                                      const std::function<void(Async::Result<QVector<Track>>)> &replyCallback,
                                      Async::RequestId request, Async::Revision revision, QVector<Track> tracks) {
                m_ratingSyncController->applyOptimisticRatings(tracks);
                if (!browsingLocalCatalogue()) loadTrackAnnotations(tracks, context);
                Async::Result<QVector<Track>> reply;
                reply.request = request;
                reply.revision = revision;
                reply.status = Async::Status::Ok;
                reply.value = std::move(tracks);
                if (replyCallback) replyCallback(std::move(reply));
                const bool revealHere = m_pendingRevealMusicExplorer
                    && !m_pendingRevealPath.isEmpty()
                    && m_musicExplorerView != nullptr
                    && m_musicExplorerView->expandedAlbumKey() == key
                    && m_pendingRevealArtist == artistKey
                    && (m_pendingRevealAlbum.isEmpty() || m_pendingRevealAlbum == key);
                if (revealHere && m_musicExplorerView->selectTrackByKey(m_pendingRevealTrackKey.isEmpty() ? m_pendingRevealPath : m_pendingRevealTrackKey)) {
                    m_pendingRevealPath.clear();
                }
            };
            if (browsingLocalCatalogue()) {
                if (m_librarySourcesChanging) return;
                LibraryReader::CatalogueQuery query{LibraryReader::CatalogueQuery::Page::Tracks, artistKey, {key}};
                query.showPlaceholders = guessedPlaceholdersEnabled();
                query.groupMode = m_artistSidebar->groupMode();
                const auto revision = ++m_readRevisions[context];
                const auto epoch = m_catalogueEpoch;
                m_libraryReader->localCatalogue(context, revision, std::move(query),
                    [this, context, revision, epoch, finishOk, done = std::move(done)](Async::Result<LibraryReader::CatalogueRows> result) mutable {
                        if (epoch != m_catalogueEpoch || !browsingLocalCatalogue()
                            || revision != m_readRevisions.value(context)) {
                            return;
                        }
                        if (result.ok()) {
                            finishOk(done, result.request, result.revision, std::move(result.value->tracks));
                            return;
                        }
                        if (!done) return;
                        Async::Result<QVector<Track>> forwarded;
                        forwarded.request = result.request;
                        forwarded.revision = result.revision;
                        forwarded.status = result.status;
                        forwarded.error = std::move(result.error);
                        done(std::move(forwarded));
                    });
            } else {
                const auto revision = ++m_readRevisions[context];
                m_libraryReader->read(context, revision, [artist, title, mpd, musicDir](LibraryReader::Stores &stores) {
                    return mpd ? stores.mpdTracksForArtist(artist, musicDir, {title}) : stores.library.tracksForArtist(artist, title);
                }, [this, context, revision, finishOk, done = std::move(done)](Async::Result<QVector<Track>> result) mutable {
                    if (revision != m_readRevisions.value(context)) return;
                    if (result.ok()) {
                        finishOk(done, result.request, result.revision, std::move(*result.value));
                        return;
                    }
                    if (done) done(std::move(result));
                });
            }
        });
    connect(m_musicExplorerView, &MusicExplorerView::albumRetryRequested, this, [this]() {
        refreshAlbumGrid(false);
    });

    connect(m_musicExplorerView, &MusicExplorerView::albumPlayNextRequested, this, &MainWindow::playNextAlbum);
    connect(m_musicExplorerView, &MusicExplorerView::albumPlayReplaceRequested, this, &MainWindow::playAlbumsReplacingQueue);
    connect(m_musicExplorerView, &MusicExplorerView::albumAddToQueueRequested, this, &MainWindow::addAlbumToQueue);
    connect(m_musicExplorerView, &MusicExplorerView::albumPlayNextTemporaryRequested, this, &MainWindow::playNextAlbumTemporary);
    connect(m_musicExplorerView, &MusicExplorerView::albumAddToQueueTemporaryRequested, this, &MainWindow::addAlbumToQueueTemporary);
    connect(m_musicExplorerView, &MusicExplorerView::albumStartRadioRequested, this, &MainWindow::startRadioFromAlbum);
    connect(m_musicExplorerView, &MusicExplorerView::albumAddToPlaylistRequested, this, [this](const QStringList &titles) {
        readArtistTracks(m_currentArtist, titles, [this](QVector<Track> tracks) { openAddToPlaylistDialog(tracks); });
    });
    connect(m_musicExplorerView->trackNavigationWidget(), &TrackTable::personalMenuRequested,
        m_ratingSyncController, &RatingSyncController::appendTrackPersonalMenu);
    connect(m_musicExplorerView, &MusicExplorerView::releaseRatingMenuRequested,
        m_ratingSyncController, &RatingSyncController::appendReleaseRatingMenu);
    connect(m_musicExplorerView, &MusicExplorerView::albumRatingChanged, this, &MainWindow::applyAlbumRating);
    connect(m_musicExplorerView, &MusicExplorerView::trackActivated, this, &MainWindow::appendAndPlayTrack);
    connect(m_musicExplorerView, &MusicExplorerView::trackPlayNextRequested, this, [this](const QVector<Track> &tracks) {
        enqueueTracksFromMenu(tracks, QueueAddMode::PlayNext, false);
    });
    connect(m_musicExplorerView, &MusicExplorerView::trackAddToQueueRequested, this, [this](const QVector<Track> &tracks) {
        enqueueTracksFromMenu(tracks, QueueAddMode::Append, false);
    });
    connect(m_musicExplorerView, &MusicExplorerView::trackPlayNextTemporaryRequested, this, [this](const QVector<Track> &tracks) {
        enqueueTracksFromMenu(tracks, QueueAddMode::PlayNext, true);
    });
    connect(m_musicExplorerView, &MusicExplorerView::trackAddToQueueTemporaryRequested, this, [this](const QVector<Track> &tracks) {
        enqueueTracksFromMenu(tracks, QueueAddMode::Append, true);
    });
    connect(m_musicExplorerView, &MusicExplorerView::trackAddToPlaylistRequested, this, &MainWindow::openAddToPlaylistDialog);
    connect(m_musicExplorerView, &MusicExplorerView::findFileRequested, this, &MainWindow::findTrackFile);
    connect(m_musicExplorerView, &MusicExplorerView::propertiesRequested, this, &MainWindow::showTrackProperties);
    connect(m_musicExplorerView, &MusicExplorerView::startRadioRequested, this, &MainWindow::startRadioFromTracks);
    connect(m_musicExplorerView, &MusicExplorerView::startArtistRadioRequested, this, &MainWindow::startArtistRadio);
    connect(m_musicExplorerView, &MusicExplorerView::trackFlagChanged, this, &MainWindow::applyTrackFlag);
    connect(m_musicExplorerView, &MusicExplorerView::trackRatingChanged, this, [this](const Track &track, int rating) {
        applyTrackRating(track, rating, QStringLiteral("music_explorer"));
    });
    connect(m_musicExplorerView, &MusicExplorerView::albumGridViewSettingsChanged,
            this, &MainWindow::saveMusicExplorerAlbumGridViewSettings);
    connect(m_musicExplorerView, &MusicExplorerView::trackTableViewSettingsChanged, this, &MainWindow::saveTrackTableViewSettings);

    m_libraryCenterStack->addWidget(m_musicExplorerView);
    m_musicExplorerView->setAlbums(m_visibleAlbums);
    if (m_albumFailureBanner != nullptr && m_albumFailureBanner->hasError()) {
        m_musicExplorerView->setAlbumLoadError(m_albumFailureBanner->error(), m_albumFailureBanner->isRefreshFailure());
    }
    return m_musicExplorerView;
}

MainPanelTarget MainWindow::libraryAlbumsPanelTarget()
{
    return {
        MainPanelId::Albums,
        QStringLiteral("Albums"),
        m_albumGrid,
        [this]() { return m_albumGrid->rowCount(); },
        [this]() { return m_albumGrid->currentRow(); },
        [this](int row) { m_albumGrid->setCurrentRow(row); },
        {},
        [this]() { narrowAlbumFilters(m_albumGrid->albumTitlesForAction()); },
        [this]() { playAlbumsNow(m_albumGrid->albumTitlesForAction()); },
        [this]() { m_albumGrid->addCurrentAlbumToQueue(); },
        [this]() { m_albumGrid->playNextCurrentAlbum(); },
        [this]() { m_albumGrid->markCurrentAlbum(); },
        [this]() { m_albumGrid->markAllAlbums(); },
        [this]() { m_albumGrid->unmarkCurrentAlbum(); },
        [this]() { m_albumGrid->unmarkAllAlbums(); },
        [this](bool explicitNavigation) {
            m_albumGrid->setRememberedOutlineVisible(false);
            // Open the highlighted artist only when the user navigated here on
            // purpose (l from the artist list); a passive focus (clicking the
            // grid) leaves the currently shown artist untouched.
            if (explicitNavigation) {
                m_artistSidebar->activateCurrentArtist();
            }
        },
        [this](int horizontal, int vertical) { m_albumGrid->moveCurrentByGrid(horizontal, vertical); },
        [this]() { clearAlbumFilter(); },
        [this]() { return m_albumGrid->searchDocuments(); },
        [this]() { m_albumGrid->addCurrentAlbumToPlaylist(); },
        [this]() { return m_albumGrid->narrowingPersistsOnReturn(); },
    };
}

MainPanelTarget MainWindow::libraryTracksPanelTarget()
{
    return {
        MainPanelId::Tracks,
        QStringLiteral("Tracks"),
        m_trackTable,
        [this]() { return m_trackTable->rowCount(); },
        [this]() { return m_trackTable->currentRow(); },
        [this](int row) { m_trackTable->setCurrentRow(row); },
        [this](int row, int direction) { m_trackTable->setCurrentRow(row, direction); },
        [this]() { m_trackTable->activateCurrentTrack(); },
        [this]() { m_trackTable->activateCurrentTrack(); },
        [this]() { m_trackTable->addCurrentTrackToQueue(); },
        [this]() { m_trackTable->playNextCurrentTrack(); },
        [this]() { m_trackTable->markCurrentTrack(); },
        [this]() { m_trackTable->markAllTracks(); },
        [this]() { m_trackTable->unmarkCurrentTrack(); },
        [this]() { m_trackTable->unmarkAllTracks(); },
        [this](bool explicitNavigation) {
            // Same as the album grid: only re-open the highlighted artist when the
            // user explicitly navigated into the tracklist, never on a stray focus.
            if (explicitNavigation) {
                m_artistSidebar->activateCurrentArtist();
            }
        },
        {},
        [this]() { clearAlbumFilter(); },
        [this]() { return m_trackTable->searchDocuments(); },
        [this]() { m_trackTable->addCurrentTrackToPlaylist(); },
    };
}

MainPanelTarget MainWindow::musicExplorerAlbumsPanelTarget(MusicExplorerView *musicExplorer)
{
    return {
        MainPanelId::Albums,
        QStringLiteral("Albums"),
        musicExplorer->albumNavigationWidget(),
        [musicExplorer]() { return musicExplorer->rowCount(); },
        [musicExplorer]() { return musicExplorer->currentRow(); },
        [musicExplorer](int row) { musicExplorer->setCurrentRow(row); },
        {},
        [musicExplorer]() { musicExplorer->activateCurrentAlbum(); },
        [this, musicExplorer]() { playAlbumsNow(musicExplorer->albumTitlesForAction()); },
        [musicExplorer]() { musicExplorer->addCurrentAlbumToQueue(); },
        [musicExplorer]() { musicExplorer->playNextCurrentAlbum(); },
        {},
        {},
        {},
        {},
        [this](bool explicitNavigation) {
            if (explicitNavigation) {
                m_artistSidebar->activateCurrentArtist();
            }
        },
        [musicExplorer](int horizontal, int vertical) { musicExplorer->moveCurrentByGrid(horizontal, vertical); },
        [musicExplorer]() { musicExplorer->collapseExpandedAlbum(); },
        [musicExplorer]() { return musicExplorer->albumSearchDocuments(); },
        [musicExplorer]() { musicExplorer->addCurrentAlbumToPlaylist(); },
        []() { return false; },
    };
}

MainPanelTarget MainWindow::musicExplorerTracksPanelTarget(MusicExplorerView *musicExplorer)
{
    TrackTable *trackTable = musicExplorer->trackNavigationWidget();
    return {
        MainPanelId::Tracks,
        QStringLiteral("Tracks"),
        trackTable,
        [musicExplorer]() { return musicExplorer->trackRowCount(); },
        [musicExplorer]() { return musicExplorer->currentTrackRow(); },
        [musicExplorer](int row) { musicExplorer->setCurrentTrackRow(row); },
        [musicExplorer](int row, int direction) { musicExplorer->setCurrentTrackRow(row, direction); },
        [trackTable]() { trackTable->activateCurrentTrack(); },
        [trackTable]() { trackTable->activateCurrentTrack(); },
        [trackTable]() { trackTable->addCurrentTrackToQueue(); },
        [trackTable]() { trackTable->playNextCurrentTrack(); },
        [trackTable]() { trackTable->markCurrentTrack(); },
        [trackTable]() { trackTable->markAllTracks(); },
        [trackTable]() { trackTable->unmarkCurrentTrack(); },
        [trackTable]() { trackTable->unmarkAllTracks(); },
        [this, musicExplorer](bool explicitNavigation) {
            if (explicitNavigation) {
                m_artistSidebar->activateCurrentArtist();
            }
            musicExplorer->expandCurrentAlbum(false);
        },
        {},
        [musicExplorer]() { musicExplorer->collapseExpandedAlbum(); },
        [musicExplorer]() { return musicExplorer->trackSearchDocuments(); },
        [trackTable]() { trackTable->addCurrentTrackToPlaylist(); },
    };
}

void MainWindow::installLibraryMainPanelTargets()
{
    if (m_panelSearch == nullptr) {
        return;
    }
    m_panelSearch->replaceTarget(libraryAlbumsPanelTarget());
    m_panelSearch->replaceTarget(libraryTracksPanelTarget());
}

void MainWindow::installMusicExplorerMainPanelTargets(MusicExplorerView *musicExplorer)
{
    if (m_panelSearch == nullptr || musicExplorer == nullptr) {
        return;
    }
    m_panelSearch->replaceTarget(musicExplorerAlbumsPanelTarget(musicExplorer));
    m_panelSearch->replaceTarget(musicExplorerTracksPanelTarget(musicExplorer));
}

PlaylistView *MainWindow::ensurePlaylistView()
{
    if (m_playlistView != nullptr) {
        return m_playlistView;
    }

    m_playlistView = new PlaylistView(m_mainStack);
    m_playlistView->setPlayIntentRevision(m_queueReplaceRevision);
    m_playlistView->setCoreClient(m_core);
    m_playlistView->setLibraryServices(m_libraryReader, m_libraryWriter);
    connect(m_playlistView, &PlaylistView::playlistNotice, this, [this](const QString &text) {
        statusBar()->showMessage(text, 5000);
    });
    connect(m_playlistView, &PlaylistView::clearPlaylistNoticeRequested, this, [this](const QString &text) {
        if (statusBar()->currentMessage() == text) statusBar()->clearMessage();
    });
    connect(m_playlistView, &PlaylistView::corePlayRequested, this, [this](const QVector<Track> &tracks, int start, qint64 source) {
        const auto id = m_playlistView->corePlaylistId(source);
        if (id.isEmpty()) replaceQueueWithTracks(tracks, start);
        else replaceQueueWithTracks(tracks, start, QStringLiteral("playlist"), source,
            m_playlistView->playlistName(source), id);
    });
    connect(m_playlistView, &PlaylistView::coreQueueRequested, this,
        [this](const QVector<Track> &tracks, bool next, bool temporary) {
            enqueueTracksFromMenu(tracks, next ? QueueAddMode::PlayNext : QueueAddMode::Append, temporary);
        });
    connect(m_playlistView, &PlaylistView::coreAddToPlaylistRequested, this, &MainWindow::openAddToPlaylistDialog);
    connect(m_playlistView, &PlaylistView::personalMenuRequested,
        m_ratingSyncController, &RatingSyncController::appendTrackPersonalMenu);
    connect(m_playlistView, &PlaylistView::coreRatingRequested, this, [this](const Track &track, int rating) {
        applyTrackRating(track, rating, QStringLiteral("playlist"));
    });
    connect(m_playlistView, &PlaylistView::corePropertiesRequested, this, &MainWindow::showTrackProperties);
    if (!m_libraryReader->readsLocalCatalogue()) {
        m_playlistView->setTrackFlagResolver([this](const QString &path, const QString &flag) {
            return cachedTrackFlag(path, flag);
        });
    }
    connect(m_playlistView, &PlaylistView::itemPathsLoaded, this, [this](const QStringList &paths) {
        if (!m_libraryReader->readsLocalCatalogue()) loadTrackAnnotationsForPaths(paths, m_playlistView);
    });
    m_playlistView->applyViewSettingsJson(m_state->setting(QStringLiteral("playlistView.view")));
    m_queueSnapshotStore->ensureLoaded();
    m_playlistView->setSavedQueueEntries(savedQueuePlaylistEntries());
    m_playlistView->setQueueIsPlaylistSourced(queueIsPlaylistSourced());
    if (!m_player->currentTrack().path.isEmpty()) {
        const qint64 sourceId = queueIsPlaylistSourced() ? m_queueSnapshotStore->sourcePlaylistId() : 0;
        m_playlistView->setNowPlaying(m_player->currentTrack().path, sourceId);
    }

    connect(m_playlistView, &PlaylistView::viewSettingsChanged, this, &MainWindow::savePlaylistViewSettings);
    connect(m_playerBar, &PlayerBar::playlistAddSongRequested, m_playlistView, &PlaylistView::addSongToCurrentPlaylist);
    connect(m_playerBar, &PlayerBar::playlistPlayRequested, m_playlistView, &PlaylistView::playCurrentPlaylist);
    connect(m_playerBar, &PlayerBar::playlistPlayNextRequested, m_playlistView, &PlaylistView::playNextCurrentPlaylist);
    connect(m_playerBar, &PlayerBar::playlistAddToQueueRequested, m_playlistView, &PlaylistView::addCurrentPlaylistToQueue);
    connect(m_playerBar, &PlayerBar::playlistRenameRequested, m_playlistView, &PlaylistView::renameCurrentPlaylist);
    connect(m_playerBar, &PlayerBar::playlistExportRequested, m_playlistView, &PlaylistView::exportCurrentPlaylist);
    connect(m_playerBar, &PlayerBar::playlistDeleteRequested, m_playlistView, &PlaylistView::deleteCurrentPlaylist);
    connect(m_playerBar, &PlayerBar::playlistMoveItemUpRequested, m_playlistView, &PlaylistView::moveCurrentItemUp);
    connect(m_playerBar, &PlayerBar::playlistMoveItemDownRequested, m_playlistView, &PlaylistView::moveCurrentItemDown);

    // Playlist view (key 5). Resolves stored paths against the live library;
    // playing a playlist replaces the queue (snapshotting the previous one).
    connect(m_playlistView, &PlaylistView::playPathsRequested, this, [this](const QStringList &paths, int startIndex) {
        const quint64 intent = beginQueueReplaceIntent();
        if (m_libraryReader->readsLocalCatalogue()) {
            readLibrary([paths](LibraryReader::Stores &stores) { return stores.library.tracksForPaths(paths); },
                [this, startIndex, intent](QVector<Track> tracks) {
                    if (intent != *m_queueReplaceRevision) return;
                    replaceQueueWithTracks(tracks, startIndex, QStringLiteral("queue"));
                });
            return;
        }
        const qint64 id = m_playlistView->currentPlaylistId();
        readLibrary([paths, id](LibraryReader::Stores &stores) {
            return std::make_pair(stores.library.tracksForPaths(paths), stores.playlists.playlist(id));
        }, [this, id, startIndex, intent](auto values) {
            if (intent != *m_queueReplaceRevision) return;
            replaceQueueWithTracks(values.first, startIndex, QStringLiteral("playlist"), id, values.second.name);
        });
    });
    connect(m_playlistView, &PlaylistView::addPathsToQueueRequested, this, [this](const QStringList &paths) {
        readLibrary([paths](LibraryReader::Stores &stores) { return stores.library.tracksForPaths(paths); },
            [this](QVector<Track> tracks) { enqueueTracksFromMenu(playableTracks(tracks), QueueAddMode::Append, false); });
    });
    connect(m_playlistView, &PlaylistView::playNextPathsRequested, this, [this](const QStringList &paths) {
        readLibrary([paths](LibraryReader::Stores &stores) { return stores.library.tracksForPaths(paths); },
            [this](QVector<Track> tracks) { enqueueTracksFromMenu(playableTracks(tracks), QueueAddMode::PlayNext, false); });
    });
    connect(m_playlistView, &PlaylistView::addPathsToQueueTemporaryRequested, this, [this](const QStringList &paths) {
        readLibrary([paths](LibraryReader::Stores &stores) { return stores.library.tracksForPaths(paths); },
            [this](QVector<Track> tracks) { enqueueTracksFromMenu(playableTracks(tracks), QueueAddMode::Append, true); });
    });
    connect(m_playlistView, &PlaylistView::playNextPathsTemporaryRequested, this, [this](const QStringList &paths) {
        readLibrary([paths](LibraryReader::Stores &stores) { return stores.library.tracksForPaths(paths); },
            [this](QVector<Track> tracks) { enqueueTracksFromMenu(playableTracks(tracks), QueueAddMode::PlayNext, true); });
    });
    connect(m_playlistView, &PlaylistView::propertiesForPathRequested, this, [this](const QString &path) {
        Track track; track.path = path; showTrackProperties(track);
    });
    connect(m_playlistView, &PlaylistView::trackFlagChanged, this, [this](const QString &path, const QString &flag, bool on) {
        Track track;
        track.path = path;
        applyTrackFlag(track, flag, on);
    });
    connect(m_playlistView, &PlaylistView::startRadioRequested, this, &MainWindow::startRadioFromSeeds);
    connect(m_playlistView, &PlaylistView::addSongRequested, this, &MainWindow::openPlaylistAddModal);
    if (!m_libraryReader->readsLocalCatalogue()) {
        connect(m_playlistView, &PlaylistView::importRequested, this, &MainWindow::openPlaylistImportDialog);
        connect(m_playlistView, &PlaylistView::importNewRequested, this, &MainWindow::importAsNewPlaylist);
        connect(m_playlistView, &PlaylistView::playlistFilesDropped, this, &MainWindow::importDroppedFiles);
        connect(m_playlistView, &PlaylistView::stopPlaylistImportRequested, this, &MainWindow::stopPlaylistImport);
        connect(m_playlistView, &PlaylistView::importInterruptRequested, this, &MainWindow::cancelDropImport);
    }
    connect(m_playlistView, &PlaylistView::editItemRequested, this, &MainWindow::openPlaylistEditModal);
    connect(m_playlistView, &PlaylistView::resolveMultiMatchesRequested, this, &MainWindow::resolvePlaylistMultiMatches);
    connect(m_playlistView, &PlaylistView::playlistItemsChanged, this, &MainWindow::syncPlaylistBackedQueue);
    connect(m_playlistView, &PlaylistView::addToPlaylistRequested, this, [this](const QStringList &paths) {
        readLibrary([paths](LibraryReader::Stores &stores) { return stores.library.tracksForPaths(paths); },
            [this](QVector<Track> tracks) { openAddToPlaylistDialog(tracks); });
    });
    connect(m_playlistView, &PlaylistView::removeAllMissingTracksRequested, this, &MainWindow::removeMissingTracks);
    connect(m_playlistView, &PlaylistView::playSavedQueueRequested, this, &MainWindow::playQueueSnapshotById);
    connect(m_playlistView, &PlaylistView::addSavedQueueToQueueRequested, this, &MainWindow::addQueueSnapshotByIdToQueue);
    connect(m_playlistView, &PlaylistView::playNextSavedQueueRequested, this, &MainWindow::playNextQueueSnapshotById);
    connect(m_playlistView, &PlaylistView::deleteSavedQueueRequested, this, &MainWindow::deleteQueueSnapshotById);
    connect(m_playlistView, &PlaylistView::deleteSavedQueuesConfirmedRequested, this,
            &MainWindow::deleteQueueSnapshotsConfirmed);
    connect(m_playlistView, &PlaylistView::trackRatingChanged, this, [this](const QString &path, int rating) {
        if (m_libraryReader->readsLocalCatalogue()) return;
        Track track; track.path = path;
        applyTrackRating(track, rating, QStringLiteral("playlist"));
    });

    m_mainStack->addWidget(m_playlistView);
    applySharedTableSettings();
    return m_playlistView;
}

namespace {

// The library views carry the right sidebar, which shows the current track's
// artwork at full width. Every other view has none, so the player bar shows
// its own small copy there.
bool showsSidebarAlbumArt(MainView view)
{
    return view == MainView::LibraryPanels || view == MainView::LibraryMusicExplorer;
}

}   // namespace

void MainWindow::switchMainView(MainView view)
{
    if (m_navBar) {
        switch (view) {
        case MainView::LibraryPanels:
        case MainView::LibraryMusicExplorer:
            m_navBar->setActiveSection(NavigationBar::Section::Library);
            break;
        case MainView::Queue:
            m_navBar->setActiveSection(NavigationBar::Section::Queue);
            break;
        case MainView::Playlist:
            m_navBar->setActiveSection(NavigationBar::Section::Playlists);
            break;
        case MainView::LibraryFileExplorer:
        case MainView::FreeRoamFileExplorer:
            m_navBar->setActiveSection(NavigationBar::Section::Files);
            break;
        case MainView::Search:
            m_navBar->setActiveSection(NavigationBar::Section::Search);
            break;
        case MainView::ExtensionCatalogue:
            m_navBar->setActiveSection(NavigationBar::Section::Extensions);
            break;
        }
    }
    if (m_loadingPage) {
        m_requestedView = view;
        m_afterLoading = {};
        switch (view) {
        case MainView::Queue: m_loadingPage->setText(tr("Loading queue…")); break;
        case MainView::Playlist: m_loadingPage->setText(tr("Loading playlists…")); break;
        case MainView::Search: m_loadingPage->setText(tr("Loading search…")); break;
        case MainView::LibraryFileExplorer:
        case MainView::FreeRoamFileExplorer: m_loadingPage->setText(tr("Loading files…")); break;
        case MainView::ExtensionCatalogue: m_loadingPage->setText(tr("Loading catalogue…")); break;
        default: m_loadingPage->setText(tr("Loading library…")); break;
        }
        return;
    }
    if (m_requestedView == MainView::ExtensionCatalogue && view != MainView::ExtensionCatalogue)
        m_requestedView.reset();
    if (m_mainView == MainView::LibraryFileExplorer && view != m_mainView && m_libraryFilePlay)
        cancelLibraryFilePlayback();
    if (m_mainView == MainView::ExtensionCatalogue && view != m_mainView && m_catalogueView) m_catalogueView->suspend();
    const bool wasBrowsing = showsSidebarAlbumArt(m_mainView);
    m_mainView = view;
    if (browsingLocalCatalogue() && wasBrowsing != showsSidebarAlbumArt(view)) {
        if (wasBrowsing) {
            ++m_catalogueEpoch;
            for (auto *context : {m_artistRequests, m_albumRequests, m_trackRequests})
                m_libraryReader->supersede(context, ++m_readRevisions[context]);
            if (m_musicExplorerView)
                m_libraryReader->supersede(m_musicExplorerView, ++m_readRevisions[m_musicExplorerView]);
        } else {
            refreshArtists();
        }
    }
    m_playerBar->setExplorerOptionsVisible(view == MainView::LibraryFileExplorer || view == MainView::FreeRoamFileExplorer);
    m_playerBar->setAlbumArtVisible(!showsSidebarAlbumArt(view));
    m_playerBar->setPlaylistViewActionsActive(view == MainView::Playlist);
    if (view == MainView::LibraryPanels) {
        m_libraryCenterStack->setCurrentWidget(m_centerSplitter);
        m_mainStack->setCurrentWidget(m_rootSplitter);
        if (m_panelSearch != nullptr) {
            installLibraryMainPanelTargets();
            m_panelSearch->activateForMainView();
        }
    } else if (view == MainView::LibraryMusicExplorer) {
        MusicExplorerView *musicExplorer = ensureMusicExplorerView();
        if (!m_currentArtist.isEmpty()) {
            musicExplorer->setAlbums(m_visibleAlbums);
        }
        m_libraryCenterStack->setCurrentWidget(musicExplorer);
        m_mainStack->setCurrentWidget(m_rootSplitter);
        if (m_panelSearch != nullptr) {
            installMusicExplorerMainPanelTargets(musicExplorer);
            m_panelSearch->activateForMainView();
            m_panelSearch->setActivePanel(MainPanelId::Albums, false);
        }
        musicExplorer->albumNavigationWidget()->setFocus(Qt::OtherFocusReason);
    } else if (view == MainView::LibraryFileExplorer) {
        if (m_panelSearch != nullptr) {
            m_panelSearch->deactivateForNonMainView();
        }
        FileExplorerView *libraryFileExplorer = ensureLibraryFileExplorer();
        refreshLibraryFileExplorer();
        m_mainStack->setCurrentWidget(libraryFileExplorer);
    } else if (view == MainView::Search) {
        if (m_panelSearch != nullptr) {
            m_panelSearch->deactivateForNonMainView();
        }
        SearchView *searchView = ensureSearchView();
        m_mainStack->setCurrentWidget(searchView);
        searchView->ensureIndexLoaded(databasePath());
        searchView->focusSearchBox();
    } else if (view == MainView::Queue) {
        if (m_panelSearch != nullptr) {
            m_panelSearch->deactivateForNonMainView();
        }
        QueueScreen *queueScreen = ensureQueueScreen();
        m_mainStack->setCurrentWidget(queueScreen);
        queueScreen->focusQueue();
    } else if (view == MainView::Playlist) {
        if (m_panelSearch != nullptr) {
            m_panelSearch->deactivateForNonMainView();
        }
        PlaylistView *playlistView = ensurePlaylistView();
        playlistView->reloadPlaylists();
        m_mainStack->setCurrentWidget(playlistView);
        playlistView->focusPlaylistList();
    } else if (view == MainView::ExtensionCatalogue) {
        if (m_panelSearch) m_panelSearch->deactivateForNonMainView();
        m_mainStack->setCurrentWidget(ensureCatalogueView());
    } else {
        if (m_panelSearch != nullptr) {
            m_panelSearch->deactivateForNonMainView();
        }
        FileExplorerView *freeRoamFileExplorer = ensureFreeRoamFileExplorer();
        freeRoamFileExplorer->setRootPath(m_freeRoamDirectory.isEmpty() ? QDir::homePath() : m_freeRoamDirectory);
        m_mainStack->setCurrentWidget(freeRoamFileExplorer);
    }
    saveMainWindowViewSettings();
}

bool MainWindow::navigateTarget(const QString &target)
{
    if (target == QStringLiteral("queue")) emit m_navBar->sectionRequested(NavigationBar::Section::Queue);
    else if (target == QStringLiteral("library")) emit m_navBar->sectionRequested(NavigationBar::Section::Library);
    else if (target == QStringLiteral("playlists")) emit m_navBar->sectionRequested(NavigationBar::Section::Playlists);
    else if (target == QStringLiteral("search")) emit m_navBar->sectionRequested(NavigationBar::Section::Search);
    else if (target == QStringLiteral("files")) emit m_navBar->sectionRequested(NavigationBar::Section::Files);
    else if (target == QStringLiteral("history"))
        QTimer::singleShot(0, this, [this] { emit m_navBar->historyRequested(); });
    else if (target == QStringLiteral("extensions-dialog")) emit m_navBar->manageExtensionsRequested(QString());
    else if (target.startsWith(QStringLiteral("extension:"))) {
        const auto parts = target.mid(10).split(QLatin1Char('/'));
        if (parts.isEmpty() || parts.size() > 2 || !m_extensionApprovalsSettled) return false;
        const auto found = std::ranges::find(m_extensions, parts.first(), &ExtensionStatus::id);
        if (found == m_extensions.end() || !extensionCanInvokeActions(found->state)
            || !found->granted.contains(ExtensionCatalogue::capability) || found->destinations.isEmpty()) return false;
        const QString destination = parts.size() == 2 ? parts.last() : found->destinations.first().id;
        if (std::ranges::find(found->destinations, destination, &ExtensionDestination::id) == found->destinations.end())
            return false;
        emit m_navBar->extensionCatalogueRequested(found->id, destination);
    } else return false;
    return true;
}

QJsonObject MainWindow::uiState() const
{
    QString section = QStringLiteral("library");
    switch (m_mainView) {
    case MainView::Queue: section = QStringLiteral("queue"); break;
    case MainView::Playlist: section = QStringLiteral("playlists"); break;
    case MainView::Search: section = QStringLiteral("search"); break;
    case MainView::LibraryFileExplorer:
    case MainView::FreeRoamFileExplorer: section = QStringLiteral("files"); break;
    case MainView::ExtensionCatalogue: section = QStringLiteral("extensions"); break;
    default: break;
    }
    QString dialog;
    for (const auto *extensions : findChildren<ExtensionsDialog *>())
        if (extensions->isVisible()) { dialog = QStringLiteral("extensions"); break; }
    ListeningHistoryPanel *historyPanel = nullptr;
    if (dialog.isEmpty()) for (const auto *history : findChildren<ScrobblingDialog *>())
        if ((historyPanel = history->visibleHistory())) { dialog = QStringLiteral("history"); section = dialog; break; }
    if (dialog.isEmpty()) {
        for (const auto *open : findChildren<QDialog *>()) {
            if (open->isVisible()) { dialog = QStringLiteral("other"); break; }
        }
    }
    QJsonArray views;
    const auto add = [&views](const QString &name, bool loaded, bool ready, bool failed = false) {
        views.append(QJsonObject{{QStringLiteral("target"), name}, {QStringLiteral("loaded"), loaded},
                                 {QStringLiteral("ready"), ready && !failed}, {QStringLiteral("failed"), failed}});
    };
    const bool attached = !m_loadingPage;
    const bool libraryFailed = attached && (m_artistSidebar->hasLoadError() || m_albumFailureBanner->hasError()
        || m_trackFailureBanner->hasError());
    const bool panelsLoaded = m_currentArtist.isEmpty()
        || (m_confirmedAlbumsArtist == m_currentArtist && m_confirmedAlbumsSource == m_librarySource
            && m_confirmedTracksArtist == m_currentArtist && m_confirmedTracksSource == m_librarySource
            && m_confirmedTracksAlbumFilter == albumFilterKey(m_selectedAlbumTitles));
    add(QStringLiteral("library"), attached, m_hasConfirmedArtists && m_confirmedArtistsSource == m_librarySource
        && panelsLoaded, libraryFailed);
    add(QStringLiteral("queue"), m_queueScreen != nullptr, m_queueScreen != nullptr);
    add(QStringLiteral("playlists"), m_playlistView != nullptr, m_playlistView && m_playlistView->isReady(), m_playlistView && m_playlistView->hasLoadError());
    add(QStringLiteral("search"), m_searchView != nullptr, m_searchView && m_searchView->isReady(), m_searchView && m_searchView->hasLoadError());
    add(QStringLiteral("files"), m_libraryFileExplorer != nullptr, m_libraryFileExplorer && m_fileExplorerReady,
        m_libraryFileExplorer && m_libraryFileExplorer->hasLoadError());
    add(QStringLiteral("history"), historyPanel != nullptr, historyPanel && historyPanel->loaded(), historyPanel && historyPanel->loadFailed());
    if (m_catalogueView && !m_catalogueView->activeExtensionId().isEmpty()) {
        add(QStringLiteral("extension:%1").arg(m_catalogueView->activeExtensionId()), true, m_catalogueView->pageReady(), m_catalogueView->pageFailed());
        add(QStringLiteral("extension:%1/%2").arg(m_catalogueView->activeExtensionId(),
            m_catalogueView->activeDestinationId()), true, m_catalogueView->pageReady(), m_catalogueView->pageFailed());
    }
    add(QStringLiteral("extensions-dialog"), dialog == QStringLiteral("extensions"), dialog == QStringLiteral("extensions"));
    QJsonArray banners;
    for (const auto &ext : m_extensions) {
        if (ext.state != ExtensionStatus::State::NeedsUpdate) continue;
        auto banner = ext.compatibilityJson();
        banner.insert(QStringLiteral("code"), extensionStateName(ext.state));
        banner.insert(QStringLiteral("extension"), ext.id);
        banners.append(banner);
    }
    const QString playbackErrorCode = m_core ? m_core->snapshot().playbackErrorCode : QString();
    const QString playbackErrorMessage = m_core ? m_core->snapshot().playbackErrorMessage : QString();
    if (!playbackErrorCode.isEmpty()) {
        banners.append(QJsonObject{
            {QStringLiteral("code"), playbackErrorCode},
            {QStringLiteral("message"), playbackErrorMessage.isEmpty() ? playbackErrorCode : playbackErrorMessage},
        });
    }
    if (!statusBar()->currentMessage().isEmpty()) {
        const QString statusCode = m_statusCode.isEmpty() ? QStringLiteral("notice") : m_statusCode;
        if (playbackErrorCode.isEmpty()
            || (statusCode != playbackErrorCode && statusCode != QStringLiteral("playback_error"))) {
            banners.append(QJsonObject{{QStringLiteral("code"), statusCode}});
        }
    }
    for (const auto *banner : {m_albumFailureBanner, m_trackFailureBanner}) {
        if (banner && banner->isVisible() && banner->hasError())
            banners.append(QJsonObject{{QStringLiteral("code"), QStringLiteral("library_read_failed")}});
    }
    return {{QStringLiteral("section"), section},
            {QStringLiteral("tab"), m_catalogueView && section == QStringLiteral("extensions")
                ? QJsonValue(m_catalogueView->activeDestinationId()) : QJsonValue(QJsonValue::Null)},
            {QStringLiteral("extension"), m_catalogueView && section == QStringLiteral("extensions")
                ? QJsonValue(m_catalogueView->activeExtensionId()) : QJsonValue(QJsonValue::Null)},
            {QStringLiteral("views"), views}, {QStringLiteral("dialog"), dialog.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(dialog)},
            {QStringLiteral("banners"), banners}, {QStringLiteral("window_visible"), isVisible()},
            {QStringLiteral("offscreen"), qApp->platformName() == QStringLiteral("offscreen")}};
}

ExtensionCatalogueView *MainWindow::ensureCatalogueView()
{
    if (m_catalogueView) return m_catalogueView;
    m_catalogueView = new ExtensionCatalogueView(m_core, m_artworkCache, m_mainStack);
    if (m_state) {
        m_catalogueView->setSettingsAccessors(
            [state = m_state](const QString &key) { return state->setting(key); },
            [state = m_state](const QString &key, const QString &val) { state->setSetting(key, val); });
    }
    m_catalogueView->setRatingLookup([this](const QVector<Track> &tracks) {
        return lookupExtensionTrackRatings(tracks);
    });
    connect(m_catalogueView, &ExtensionCatalogueView::trackRatingChanged, this,
        [this](const Track &track, int rating) {
            applyTrackRating(track, rating, QStringLiteral("extension_catalogue"));
        });
    connect(m_catalogueView, &ExtensionCatalogueView::startExtensionRadioRequested,
            this, &MainWindow::startExtensionRadioFromTrack);
    connect(m_catalogueView, &ExtensionCatalogueView::personalMenuRequested,
            m_ratingSyncController, &RatingSyncController::appendTrackPersonalMenu);
    if (m_player) {
        m_catalogueView->setPlayingTrackPath(m_player->currentTrack().path);
    }
    m_mainStack->addWidget(m_catalogueView);
    connect(m_catalogueView, &ExtensionCatalogueView::backRequested, this, [this] {
        switchMainView(m_preCatalogueView);
        if (m_preCatalogueFocus && m_preCatalogueFocus->isVisible()) m_preCatalogueFocus->setFocus(Qt::OtherFocusReason);
        m_preCatalogueFocus.clear();
    });
    connect(m_catalogueView, &ExtensionCatalogueView::accountsRequested, this,
        [this](const QString &id, const QString &account) {
            const QPointer<QWidget> focus = m_catalogueView->focusWidget();
            auto *dialog = new ExtensionsDialog(m_core, this, id, account);
            dialog->setAttribute(Qt::WA_DeleteOnClose);
            connect(dialog, &QDialog::finished, this, [focus] {
                if (focus && focus->isVisible()) focus->setFocus(Qt::OtherFocusReason);
            });
            dialog->open();
        });
    connect(m_catalogueView, &ExtensionCatalogueView::destinationRequested, this, &MainWindow::openCatalogue);
    connect(m_catalogueView, &ExtensionCatalogueView::directActionRequested, this,
        [this](ExtensionCatalogue::DirectActionSelection selection, const QString &description) {
            statusBar()->showMessage(QStringLiteral("Loading %1…").arg(description), 3000);
            m_core->submitDirectCatalogueAction(this, std::move(selection),
                [owner = QPointer<MainWindow>(this), description](QJsonObject reply) {
                    if (!owner) return;
                    const auto error = reply.value(QStringLiteral("error")).toString();
                    const auto message = reply.value(QStringLiteral("message")).toString();
                    if (!error.isEmpty()) {
                        owner->statusBar()->showMessage(error, 7000);
                    } else if (!message.isEmpty()) {
                        owner->statusBar()->showMessage(message, 5000);
                    } else {
                        owner->statusBar()->showMessage(QStringLiteral("Queued %1").arg(description), 3500);
                    }
                });
        });
    connect(m_catalogueView, &ExtensionCatalogueView::extensionActionRequested, this,
        [this](const QString &id, const ExtensionAction &action) {
            emit m_playerBar->extensionActionRequested(id, action);
        });
    connect(m_catalogueView, &ExtensionCatalogueView::actionRequested, this,
        [this](ExtensionCatalogue::ActionSelection selection, const QString &title,
               const QVector<ExtensionActionField> &fields) {
            const auto submit = [this, selection](QJsonObject input) {
                m_core->post([owner = QPointer<MainWindow>(this), selection, input = std::move(input)](AppCore &core) {
                    core.submitCatalogueAction(selection, input, [owner](QJsonObject reply) {
                        if (!owner) return;
                        QMetaObject::invokeMethod(owner, [owner, reply = std::move(reply)] {
                            if (!owner) return;
                            const auto error = reply.value(QStringLiteral("error")).toString();
                            const auto message = reply.value(QStringLiteral("message")).toString();
                            owner->statusBar()->showMessage(error.isEmpty()
                                ? (message.isEmpty() ? QStringLiteral("Catalogue action completed.") : message) : error, 7000);
                        }, Qt::QueuedConnection);
                    });
                });
            };
            if (fields.isEmpty()) return submit({});
            auto *dialog = new QDialog(this);
            dialog->setAttribute(Qt::WA_DeleteOnClose);
            dialog->setWindowTitle(title);
            auto *form = new QFormLayout(dialog);
            QVector<QLineEdit *> edits;
            for (const auto &field : fields) {
                auto *description = new QLabel(field.label, dialog);
                description->setTextFormat(Qt::PlainText);
                auto *edit = new QLineEdit(dialog);
                edit->setMaxLength(1024);
                description->setBuddy(edit);
                form->addRow(description, edit);
                edits.append(edit);
            }
            auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, dialog);
            form->addRow(buttons);
            connect(buttons, &QDialogButtonBox::accepted, dialog, &QDialog::accept);
            connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
            connect(dialog, &QDialog::accepted, this, [submit, fields, edits] {
                QJsonObject input;
                for (qsizetype i = 0; i < fields.size(); ++i) input.insert(fields[i].id, edits[i]->text());
                submit(std::move(input));
            });
            dialog->open();
        });
    return m_catalogueView;
}

void MainWindow::openCatalogue(const QString &extensionId, const QString &destinationId)
{
    const auto extension = std::ranges::find(m_extensions, extensionId, &ExtensionStatus::id);
    if (extension == m_extensions.end() || !extensionCanInvokeActions(extension->state)
        || !extension->granted.contains(ExtensionCatalogue::capability)
        || extension->destinations.isEmpty()) {
        return;
    }
    const bool resumeRequested = destinationId.isEmpty();
    ExtensionDestination destCopy = extension->destinations.first();
    if (!resumeRequested) {
        const auto destination = std::ranges::find(extension->destinations, destinationId, &ExtensionDestination::id);
        if (destination == extension->destinations.end()) return;
        destCopy = *destination;
    }
    const ExtensionStatus extCopy = *extension;
    ensureCatalogueView();
    if (m_mainView != MainView::ExtensionCatalogue) {
        m_preCatalogueView = m_mainView;
        auto *focus = QApplication::focusWidget();
        auto *active = m_mainStack->currentWidget();
        m_preCatalogueFocus = focus && isAncestorOf(focus) && !qobject_cast<QMenu *>(focus) && !qobject_cast<QMenuBar *>(focus)
            ? focus : active ? active->focusWidget() : nullptr;
        switchMainView(MainView::ExtensionCatalogue);
    }
    if (m_navBar) m_navBar->setExtensions(m_extensions, extCopy.id);
    m_catalogueView->setExtensions(m_extensions);
    if (resumeRequested) {
        m_catalogueView->resumeOrOpen(extCopy, destCopy);
    } else {
        m_catalogueView->open(extCopy, destCopy);
    }
}

void MainWindow::openExtensionTrackDetail(const Track &track, ExtensionCatalogue::SubjectKind kind,
                                          const QString &displayTitle)
{
    const bool album = kind == ExtensionCatalogue::SubjectKind::Release;
    const auto &itemKey = album ? track.extensionAlbumKey : track.extensionArtistKey;
    if (itemKey.isEmpty() || !track.hasServiceSource()) return;
    const auto route = m_core->serviceRouting()->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
    if (route.status != ServiceRouteResult::Status::Routed) {
        statusBar()->showMessage(route.message, 5000);
        return;
    }
    const auto &extensionId = route.extensionId;
    const auto extension = std::ranges::find(m_extensions, extensionId, &ExtensionStatus::id);
    if (extension == m_extensions.end() || !extensionCanInvokeActions(extension->state)
        || !extension->granted.contains(ExtensionCatalogue::capability)
        || extension->destinations.isEmpty()) {
        return;
    }
    const ExtensionStatus extCopy = *extension;
    ensureCatalogueView();
    if (m_mainView != MainView::ExtensionCatalogue) {
        m_preCatalogueView = m_mainView;
        auto *focus = QApplication::focusWidget();
        auto *active = m_mainStack->currentWidget();
        m_preCatalogueFocus = focus && isAncestorOf(focus) && !qobject_cast<QMenu *>(focus) && !qobject_cast<QMenuBar *>(focus)
            ? focus : active ? active->focusWidget() : nullptr;
        switchMainView(MainView::ExtensionCatalogue);
    }
    if (m_navBar) m_navBar->setExtensions(m_extensions, extCopy.id);
    m_catalogueView->setExtensions(m_extensions);
    const auto &title = displayTitle.isEmpty() ? (album ? track.albumTitle : track.artistName) : displayTitle;
    m_catalogueView->openItemDetail(extCopy, kind, itemKey, title, route.connectionId);
}

bool MainWindow::showDemoArtist(const QString &artistName)
{
    switchMainView(MainView::LibraryPanels);
    if (!m_artistSidebar->selectArtist(artistName)) {
        if (m_artistSidebar->rowCount() == 0) return true;
        m_artistSidebar->setCurrentRow(0);
    }
    showArtist(m_artistSidebar->currentArtistKey(), /*forceReload=*/true, /*clearAlbumSelectionOnArtistChange=*/true);
    return true;
}

bool MainWindow::showDemoAlbum(const QString &artistName, const QString &albumTitle, QString *error)
{
    if (!showDemoArtist(artistName)) {
        if (error != nullptr) {
            *error = QStringLiteral("artist not found for demo capture: %1").arg(artistName);
        }
        return false;
    }
    if (!m_albumGrid->selectAlbumTitleForDemo(albumTitle)) {
        m_albumGrid->setCurrentRow(0);
    }
    m_trackTable->setFocus(Qt::OtherFocusReason);
    return true;
}

void MainWindow::showDemoNowPlaying(const QString &query, bool playing, double positionRatio, std::function<void(bool, QString)> done)
{
    const QString needle = query.trimmed();
    const QVector<Track> queue = m_player->queue();
    auto *context = new QObject(this);
    m_libraryReader->read(context, 1, [needle, queue](LibraryReader::Stores &stores) {
        Track track = stores.library.trackForPath(needle);
        if (track.path.isEmpty()) {
            const auto matches = stores.library.searchTracksLike(needle, 1);
            if (!matches.isEmpty()) track = matches.first();
        }
        if (track.path.isEmpty() && !queue.isEmpty()) track = queue.first();
        if (track.path.isEmpty()) {
            const auto artists = stores.library.albumArtists();
            if (!artists.isEmpty()) {
                const auto tracks = stores.library.tracksForArtist(artists.first().name);
                if (!tracks.isEmpty()) track = tracks.first();
            }
        }
        return track;
    }, [this, context, playing, positionRatio, done = std::move(done)](Async::Result<Track> result) mutable {
        context->deleteLater();
        if (!result.ok()) { done(false, result.error.message); return; }
        const auto track = *result.value;
        if (track.path.isEmpty()) { done(true, {}); return; }
        m_core->post([track](AppCore &core) {
            auto queuedTracks = core.player()->queue();
            auto found = queuedTracks.end();
            if (!track.queueOccurrenceId.isEmpty()) {
                found = std::ranges::find(queuedTracks, track.queueOccurrenceId, &Track::queueOccurrenceId);
            }
            if (found == queuedTracks.end()) {
                found = std::ranges::find(queuedTracks, track.path, &Track::path);
            }
            const int index = static_cast<int>(std::distance(queuedTracks.begin(), found));
            if (found == queuedTracks.end()) queuedTracks.append(track);
            core.player()->resetQueue(queuedTracks, index, index + 1,
                                      PlayerCore::QueueResetIntent::IntentionalReplace);
            core.player()->presentTrack(track);
        });
        m_core->barrier(this, [this, track, playing, positionRatio, done = std::move(done)]() mutable {
            presentNowPlaying(track);
            const auto duration = std::max<qint64>(0, track.durationMs);
            m_playerBar->setPosition(std::llround(static_cast<double>(duration) * std::clamp(positionRatio, 0.0, 1.0)), duration);
            m_playerBar->setPlaying(playing);
            done(true, {});
        });
    });
}


void MainWindow::showDemoPlaylist(const QString &name, const QString &trackQuery)
{
    switchMainView(MainView::Playlist);
    m_playlistView->selectForDemo(name, trackQuery);
}

void MainWindow::showDemoLibraryTrack(const QString &query)
{
    const QString album = m_albumGrid->currentAlbumKey();
    m_selectedAlbumTitles = album.isEmpty() ? QStringList() : QStringList{album};
    m_selectedAlbumTitle = album;
    showArtist(m_currentArtist, true, false);
    m_albumGrid->selectAlbumTitleForDemo(album);
    m_trackTable->setCurrentRow(std::max(0, Search::firstPanelMatchRow(m_trackTable->searchDocuments(), query)));
    if (m_panelSearch != nullptr) m_panelSearch->setActivePanel(MainPanelId::Tracks, true);
}

void MainWindow::showDemoQueue(const QString &query)
{
    switchMainView(MainView::Queue);
    m_queueScreen->selectForDemo(query);
}

void MainWindow::showDemoFileExplorer(bool library, const QString &path, const QString &trackQuery)
{
    if (library) {
        m_libraryExplorerDirectory = path.trimmed().isEmpty() ? QString() : cleanDirectoryPath(path);
        switchMainView(MainView::LibraryFileExplorer);
        refreshLibraryFileExplorer([this, trackQuery] { m_libraryFileExplorer->selectTrackForDemo(trackQuery); });
    } else {
        if (QFileInfo(path).isDir()) m_freeRoamDirectory = QFileInfo(path).absoluteFilePath();
        switchMainView(MainView::FreeRoamFileExplorer);
        m_freeRoamFileExplorer->selectTrackForDemo(trackQuery);
    }
}

void MainWindow::toggleFileExplorerView()
{
    if (m_mainView == MainView::LibraryFileExplorer) {
        switchMainView(MainView::FreeRoamFileExplorer);
    } else {
        switchMainView(MainView::LibraryFileExplorer);
    }
}

void MainWindow::jumpToPlayingSong()
{
    if (m_player->currentTrack().path.isEmpty()) {
        statusBar()->showMessage(QStringLiteral("Nothing is playing"), 3000);
        return;
    }
    revealTrackInLibrary(m_player->currentTrack());
}

void MainWindow::revealTrackInLibrary(const Track &track)
{
    if (track.hasServiceSource()) {
        statusBar()->showMessage(QStringLiteral("This track belongs to an extension and has no local library file"), 5000);
        return;
    }

    if (track.path.isEmpty()) {
        return;
    }

    if (browsingLocalCatalogue() && (m_mainView == MainView::LibraryPanels || m_mainView == MainView::LibraryMusicExplorer)) {
        if (!track.localCatalogue) {
            statusBar()->showMessage(QStringLiteral("The track has no current Core catalogue selection"), 5000);
            return;
        }
        const auto &identity = *track.localCatalogue;
        if (!m_artistSidebar->selectArtist(identity.artistKey)
            && m_artistSidebar->groupMode() != BrowseGroupMode::AlbumArtist) {
            m_artistSidebar->setGroupMode(BrowseGroupMode::AlbumArtist);
            m_coreArtist = identity.artistKey;
            m_coreAlbums = identity.albumKey;
            m_pendingRevealPath = track.path;
            m_pendingRevealTrackKey = track.selectionKey();
            m_pendingRevealArtist = identity.artistKey;
            m_pendingRevealAlbum = identity.albumKey;
            m_pendingRevealMusicExplorer = m_mainView == MainView::LibraryMusicExplorer;
            m_selectedAlbumTitles = {identity.albumKey};
            if (!m_pendingRevealMusicExplorer && m_panelSearch)
                m_panelSearch->setActivePanel(MainPanelId::Tracks, true);
            return;
        }
        m_pendingRevealPath = track.path;
        m_pendingRevealTrackKey = track.selectionKey();
        m_pendingRevealArtist = identity.artistKey;
        m_pendingRevealAlbum = identity.albumKey;
        m_pendingRevealMusicExplorer = m_mainView == MainView::LibraryMusicExplorer;
        m_selectedAlbumTitles = {identity.albumKey};
        showArtist(identity.artistKey, true, false);
        if (!m_pendingRevealMusicExplorer && m_panelSearch)
            m_panelSearch->setActivePanel(MainPanelId::Tracks, true);
        return;
    }

    switch (m_mainView) {
    case MainView::LibraryPanels: {
        const QString artist = !track.albumArtistName.trimmed().isEmpty()
            ? track.albumArtistName
            : track.artistName;
        if (!artist.isEmpty()) {
            // Narrow to the album as part of the reveal. h from Tracks clears
            // that narrowing, so jumping back to the full artist remains cheap.
            m_selectedAlbumTitles = track.albumTitle.isEmpty() ? QStringList() : QStringList{track.albumTitle};
            m_selectedAlbumTitle = track.albumTitle;
            m_artistSidebar->selectArtist(artist);
            showArtist(artist, false, false);
        }
        if (m_panelSearch != nullptr) {
            m_panelSearch->setActivePanel(MainPanelId::Tracks, true);
        }
        if (!artist.isEmpty()) {
            m_pendingRevealPath = track.path;
            m_pendingRevealArtist = artist;
            m_pendingRevealAlbum = track.albumTitle;
            m_pendingRevealMusicExplorer = false;
        }
        if (m_trackTable->selectTrackByPath(track.path)) {
            m_pendingRevealPath.clear();
        }
        break;
    }
    case MainView::LibraryMusicExplorer: {
        const QString artist = !track.albumArtistName.trimmed().isEmpty()
            ? track.albumArtistName
            : track.artistName;
        if (!artist.isEmpty()) {
            m_pendingRevealPath = track.path;
            m_pendingRevealArtist = artist;
            m_pendingRevealAlbum = track.albumTitle;
            m_pendingRevealMusicExplorer = true;
            m_artistSidebar->selectArtist(artist);
            showArtist(artist, false, true);
            MusicExplorerView *musicExplorer = ensureMusicExplorerView();
            if (!track.albumTitle.isEmpty()) {
                musicExplorer->selectAlbumTitle(track.albumTitle, true);
            }
            if (musicExplorer->selectTrackByPath(track.path)) {
                m_pendingRevealPath.clear();
            }
        }
        break;
    }
    case MainView::LibraryFileExplorer:
        ensureLibraryFileExplorer()->revealFile(track.path);
        break;
    case MainView::FreeRoamFileExplorer: {
        readLibrary([track](LibraryReader::Stores &stores) {
            return PathResolver(stores.library.linkRoots()).resolveLocalPath(track.path, PathUse::Read).preferredPath;
        }, [this, track](QString resolved) {
            if (m_mainView == MainView::FreeRoamFileExplorer) ensureFreeRoamFileExplorer()->revealFile(resolved.isEmpty() ? track.path : resolved);
        });
        break;
    }
    case MainView::Search:
        // Search view has no reveal concept; switch to library panels and reveal there
        switchMainView(MainView::LibraryPanels);
        revealTrackInLibrary(track);
        break;
    case MainView::Queue:
    case MainView::Playlist:
    case MainView::ExtensionCatalogue:
        switchMainView(MainView::LibraryPanels);
        revealTrackInLibrary(track);
        break;
    }
}

void MainWindow::clearPendingReveal()
{
    m_pendingRevealPath.clear();
    m_pendingRevealTrackKey.clear();
    m_pendingRevealArtist.clear();
    m_pendingRevealAlbum.clear();
    m_pendingRevealMusicExplorer = false;
}

void MainWindow::setLibraryExplorerDirectory(const QString &path)
{
    m_libraryExplorerDirectory = path.isEmpty() ? QString{} : cleanDirectoryPath(path);
    if (m_libraryReader->readsLocalCatalogue() && m_libraryFileExplorer
        && m_libraryFileExplorer->currentDirectory() != m_libraryExplorerDirectory) {
        m_libraryFileExplorer->setRootPath(m_libraryExplorerDirectory);
        m_libraryFileExplorer->setLibraryEntries({}, {});
    }
    refreshLibraryFileExplorer({}, true);
    saveMainWindowViewSettings();
    if (!m_libraryReader->readsLocalCatalogue()) ensureDirectoryScanned(m_libraryExplorerDirectory);
}

QString MainWindow::browsableDirectoryPath(const QString &path)
{
    if (path.isEmpty()) {
        return {};
    }
    const QString cleaned = cleanDirectoryPath(path);
    const QFileInfo info(cleaned);
    return info.exists() && info.isDir() && QDir(cleaned).isReadable() ? cleaned : QString();
}

QString MainWindow::restoredFreeRoamDirectory(const QString &path)
{
    const QString restored = browsableDirectoryPath(path);
    if (!restored.isEmpty()) {
        return restored;
    }
    const QString home = browsableDirectoryPath(QDir::homePath());
    return home.isEmpty() ? browsableDirectoryPath(QDir::rootPath()) : home;
}

void MainWindow::setFreeRoamDirectory(const QString &path)
{
    const QString directory = browsableDirectoryPath(path);
    if (directory.isEmpty()) {
        return;
    }
    m_freeRoamDirectory = directory;
    if (m_freeRoamFileExplorer != nullptr) {
        m_freeRoamFileExplorer->setRootPath(m_freeRoamDirectory);
    }
    saveMainWindowViewSettings();
}

void MainWindow::refreshLibraryFileExplorer(std::function<void()> loaded, bool prioritizePending)
{
    if (!m_libraryFileExplorer || m_librarySourcesChanging) return;
    m_fileExplorerReady = false;
    const QString directory = m_libraryExplorerDirectory;
    const auto revision = ++m_readRevisions[m_directoryRequests];
    m_libraryReader->localDirectory(m_directoryRequests, revision, directory,
        [this, directory, revision, prioritizePending, loaded = std::move(loaded)](Async::Result<LibraryReader::DirectoryRows> result) {
            if (revision != m_readRevisions.value(m_directoryRequests)
                || directory != m_libraryExplorerDirectory
                || !m_libraryFileExplorer) {
                return;
            }
            if (result.status == Async::Status::Canceled || result.status == Async::Status::Superseded) {
                return;
            }
            if (result.status == Async::Status::Failed) {
                Async::recordDiagnostic(QStringLiteral("library_file_explorer"), result.error);
                const bool sameScopeConfirmed = m_hasConfirmedExplorerDirectory
                    && m_confirmedExplorerDirectory == directory
                    && m_libraryFileExplorer->entryCount() > 0;
                if (!sameScopeConfirmed && m_libraryReader->readsLocalCatalogue()) {
                    m_libraryFileExplorer->setLibraryEntries({}, {});
                }
                m_libraryFileExplorer->setLoadError(result.error, sameScopeConfirmed);
                showStorageError(result.error);
                return;
            }
            if (!result.ok()) return;
            const auto &rows = *result.value;
            if (rows.hasUnrepresentableNames)
                statusBar()->showMessage(QStringLiteral("Some library paths cannot be displayed in this locale"), 5000);
            if (!directory.isEmpty() && rows.directories.isEmpty() && rows.tracks.isEmpty()) {
                m_libraryExplorerDirectory.clear();
                m_hasConfirmedExplorerDirectory = true;
                m_confirmedExplorerDirectory.clear();
                m_libraryFileExplorer->setRootPath(QString());
                m_libraryFileExplorer->setLibraryEntries(rows.rootDirectories, {});
                m_fileExplorerReady = true;
                return;
            }
            auto tracks = rows.tracks;
            m_ratingSyncController->applyOptimisticRatings(tracks);
            m_hasConfirmedExplorerDirectory = true;
            m_confirmedExplorerDirectory = directory;
            m_libraryFileExplorer->setRootPath(directory);
            m_libraryFileExplorer->setLibraryEntries(rows.directories, tracks);
            m_fileExplorerReady = true;
            if (!m_libraryReader->readsLocalCatalogue()) loadTrackAnnotations(tracks, m_directoryRequests);
            if (prioritizePending && rows.hasPendingFiles) ensureDirectoryScanned(directory);
            if (loaded) loaded();
        });
}



void MainWindow::adoptQueueSession()
{
    syncQueueState();
    m_rightSidebar->setCurrentIndex(m_player->queueIndex(), /*reveal=*/true);
    m_playerBar->setRepeatMode(m_player->repeatMode());
    m_playerBar->setShuffleMode(m_player->shuffleMode());
    if (!m_player->currentTrack().path.isEmpty()) {
        presentTrack(m_player->currentTrack(), false);
        updatePlaybackPosition();
    }
    m_playerBar->setPlaying(m_playback->state() == PlaybackBackend::State::Playing
                            || m_playback->state() == PlaybackBackend::State::Buffering);
    if (const auto pending = m_player->pendingDsdTakeoverRequest()) {
        showDsdTakeoverPrompt(pending->track, pending->device);
    }
}

void MainWindow::saveQueueState() { m_queueSnapshotStore->saveQueueState(); }

void MainWindow::scheduleQueueStateSave(bool immediate) { m_queueSnapshotStore->scheduleQueueStateSave(immediate); }

QJsonObject MainWindow::queueSnapshotObject(const QString &name, const QString &source) const { return m_queueSnapshotStore->queueSnapshotObject(name, source); }

QVector<Track> MainWindow::tracksFromSnapshotObject(const QJsonObject &snapshot) const
{
    QVector<Track> tracks;
    for (const auto &value : snapshot.value(QStringLiteral("tracks")).toArray()) {
        Track track = QueueSession::snapshotTrackFromJson(value.toObject());
        track.queueOccurrenceId.clear();
        if (!track.path.isEmpty()) tracks.push_back(std::move(track));
    }
    return tracks;
}


QJsonObject MainWindow::loadQueueSnapshotsRoot() const { return m_queueSnapshotStore->loadQueueSnapshotsRoot(); }

QVector<SavedQueuePlaylistEntry> MainWindow::savedQueuePlaylistEntries() const
{
    QVector<SavedQueuePlaylistEntry> entries;
    const QJsonObject root = loadQueueSnapshotsRoot();
    int ordinal = 1;
    const auto appendSnapshot = [this, &entries, &ordinal](const QJsonObject &snapshot,
                                                           SavedQueuePlaylistEntry::Kind kind) {
        const QString id = snapshot.value(QStringLiteral("id")).toString();
        if (id.isEmpty()) {
            return;
        }
        QVector<Track> tracks = tracksFromSnapshotObject(snapshot);
        if (tracks.isEmpty()) {
            return;
        }
        if (m_ratingSyncController != nullptr) {
            m_ratingSyncController->applyOptimisticRatings(tracks);
        }
        SavedQueuePlaylistEntry entry;
        entry.id = id;
        entry.snapshotKey = queueSnapshotKey(snapshot);
        entry.savedAt = queueSnapshotSavedAt(snapshot);
        entry.name = queueSnapshotLabel(snapshot, defaultSavedQueueName(ordinal++));
        entry.meta = queueSnapshotTimestamp(entry.savedAt);
        entry.kind = kind;
        entry.items.reserve(tracks.size());
        for (int i = 0; i < tracks.size(); ++i) {
            const Track &track = tracks.at(i);
            PlaylistItem item = playlistItemFromTrack(track, QString());
            const auto route = m_core->serviceRouting()->routeTrack(track);
            const auto wait = m_core->serviceRouting()->playbackWaitReason(track, route);
            if (route.status != ServiceRouteResult::Status::Routed || !wait.isEmpty()) {
                switch (route.status) {
                case ServiceRouteResult::Status::Ambiguous:
                    item.routeIssue.kind = ListingRouteFailure::Kind::Ambiguous;
                    break;
                case ServiceRouteResult::Status::AccountNotSignedIn:
                    item.routeIssue.kind = ListingRouteFailure::Kind::AccountNotSignedIn;
                    break;
                case ServiceRouteResult::Status::ChooseAccount:
                    item.routeIssue.kind = ListingRouteFailure::Kind::ChooseAccount;
                    break;
                case ServiceRouteResult::Status::ExtensionDisabled:
                    item.routeIssue.kind = ListingRouteFailure::Kind::ExtensionDisabled;
                    break;
                case ServiceRouteResult::Status::ConnectionsLoading:
                case ServiceRouteResult::Status::NoProvider:
                case ServiceRouteResult::Status::Routed:
                    item.routeIssue.kind = ListingRouteFailure::Kind::NoProvider;
                    break;
                }
                item.routeIssue.message = wait.isEmpty() ? route.message : wait;
            }
            item.ordinal = i;
            entry.items.push_back(item);
        }
        entries.push_back(entry);
    };

    for (const QJsonObject &snapshot : automaticQueueSnapshotsFromRoot(root)) {
        appendSnapshot(snapshot,
                       queueSnapshotIsRadio(snapshot) ? SavedQueuePlaylistEntry::Kind::Radio
                                                      : SavedQueuePlaylistEntry::Kind::Auto);
    }
    for (const QJsonValue &value : root.value(QStringLiteral("saved")).toArray()) {
        appendSnapshot(value.toObject(), SavedQueuePlaylistEntry::Kind::Manual);
    }
    return entries;
}

QJsonObject MainWindow::queueSnapshotByKey(const QString &key) const { return m_queueSnapshotStore->queueSnapshotByKey(key); }

void MainWindow::refreshSavedQueuePlaylistEntries()
{
    if (m_playlistView != nullptr) {
        m_playlistView->setSavedQueueEntries(savedQueuePlaylistEntries());
    }
}

void MainWindow::playQueueSnapshotById(const QString &id, int startIndex)
{
    const QJsonObject snapshot = queueSnapshotByKey(id);
    const QVector<Track> tracks = tracksFromSnapshotObject(snapshot);
    if (tracks.isEmpty()) {
        statusBar()->showMessage(QStringLiteral("Saved queue is empty"), 3000);
        return;
    }
    beginQueueReplaceIntent();
    m_queueSnapshotStore->restoreSnapshot(snapshot, queueSnapshotKey(snapshot),
                                          std::clamp(startIndex, 0, static_cast<int>(tracks.size()) - 1));
}

void MainWindow::enqueueSavedQueueTracks(const QVector<Track> &tracks, bool playNext)
{
    m_core->post(CoreCommand{
        .kind = playNext ? CoreCommand::Kind::PlayTracksNext : CoreCommand::Kind::AppendTracks,
        .tracks = tracks,
    });
}

void MainWindow::addQueueSnapshotByIdToQueue(const QString &id)
{
    const QVector<Track> tracks = tracksFromSnapshotObject(queueSnapshotByKey(id));
    if (tracks.isEmpty()) {
        statusBar()->showMessage(QStringLiteral("Saved queue is empty"), 3000);
        return;
    }
    enqueueSavedQueueTracks(tracks, m_player->radioActive());
}

void MainWindow::playNextQueueSnapshotById(const QString &id)
{
    const QVector<Track> tracks = tracksFromSnapshotObject(queueSnapshotByKey(id));
    if (tracks.isEmpty()) {
        statusBar()->showMessage(QStringLiteral("Saved queue is empty"), 3000);
        return;
    }
    enqueueSavedQueueTracks(tracks, true);
}

void MainWindow::deleteQueueSnapshotById(const QString &id)
{
    if (id.isEmpty()) {
        return;
    }
    const QJsonObject snapshot = queueSnapshotByKey(id);
    const QString name = queueSnapshotLabel(snapshot, QStringLiteral("saved queue"));
    const QString meta = queueSnapshotTimestamp(queueSnapshotSavedAt(snapshot));
    QMessageBox box(this);
    box.setIcon(QMessageBox::Warning);
    box.setWindowTitle(QStringLiteral("Delete saved queue"));
    box.setText(QStringLiteral("Delete \"%1\"?").arg(name));
    if (!meta.isEmpty()) {
        box.setInformativeText(QStringLiteral("Saved at %1. This only removes the saved queue entry; it does not change the current queue.").arg(meta));
    } else {
        box.setInformativeText(QStringLiteral("This only removes the saved queue entry; it does not change the current queue."));
    }
    QPushButton *deleteButton = box.addButton(QStringLiteral("Delete"), QMessageBox::DestructiveRole);
    box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(QMessageBox::Cancel);
    box.exec();
    if (box.clickedButton() != deleteButton) {
        return;
    }

    m_queueSnapshotStore->removeSnapshots(this, {id}, [](int) {});
    statusBar()->showMessage(QStringLiteral("Deleted \"%1\"").arg(name), 4000);
}

void MainWindow::deleteQueueSnapshotsConfirmed(const QStringList &ids)
{
    m_queueSnapshotStore->removeSnapshots(this, ids, [this](int removed) {
        if (removed == 0) {
            return;
        }
        statusBar()->showMessage(QStringLiteral("Deleted %1 saved queue%2")
                                     .arg(removed)
                                     .arg(removed == 1 ? QString() : QStringLiteral("s")),
                                 4000);
    });
}

int MainWindow::savedQueueLimitSetting() const { return m_queueSnapshotStore->savedQueueLimitSetting(); }

int MainWindow::radioSavedQueueLimitSetting() const { return m_queueSnapshotStore->radioSavedQueueLimitSetting(); }

bool MainWindow::savedQueueUnlimitedSetting() const { return m_queueSnapshotStore->savedQueueUnlimitedSetting(); }

bool MainWindow::radioSavedQueueUnlimitedSetting() const { return m_queueSnapshotStore->radioSavedQueueUnlimitedSetting(); }

void MainWindow::configureSavedQueueLimit()
{
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Saved queue limits"));
    auto *layout = new QVBoxLayout(&dialog);
    auto *regularLimit = new QCheckBox(
        QStringLiteral("Limit regular automatic saved queues to %1").arg(kAutomaticSavedQueueLimit),
        &dialog);
    regularLimit->setChecked(!savedQueueUnlimitedSetting());
    auto *radioLimit = new QCheckBox(
        QStringLiteral("Limit radio session saved queues to %1").arg(kAutomaticSavedQueueLimit),
        &dialog);
    radioLimit->setChecked(!radioSavedQueueUnlimitedSetting());
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    layout->addWidget(regularLimit);
    layout->addWidget(radioLimit);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    m_queueSnapshotStore->applySavedQueueLimits(!regularLimit->isChecked(), !radioLimit->isChecked());
    statusBar()->showMessage(QStringLiteral("Saved queue limits updated"), 4000);
}

void MainWindow::ensureCurrentQueueIdentity() { m_queueSnapshotStore->ensureCurrentQueueIdentity(); }

bool MainWindow::currentQueueBacklogEligible() const { return m_queueSnapshotStore->currentQueueBacklogEligible(); }

void MainWindow::pushCurrentQueueToBacklog(const QString &name, const QString &source) { m_queueSnapshotStore->pushCurrentQueueToBacklog(name, source); }

void MainWindow::snapshotCurrentQueueAsPrevious(const QString &source) { m_queueSnapshotStore->snapshotCurrentQueueAsPrevious(source); }

void MainWindow::markQueueAsSpontaneous(const QString &id) { m_queueSnapshotStore->markQueueAsSpontaneous(id); }

bool MainWindow::queueIsPlaylistSourced() const
{
    return m_queueSnapshotStore->sourceKind() == QStringLiteral("playlist")
        && (m_libraryReader->readsLocalCatalogue() ? !m_queueSnapshotStore->sourcePlaylistCoreId().isEmpty()
                                                  : m_queueSnapshotStore->sourcePlaylistId() > 0);
}

void MainWindow::unlinkQueueFromPlaylist()
{
    if (!queueIsPlaylistSourced()) {
        return;
    }
    // Keep the tracks and the same queue identity; just sever the playlist link so
    // later edits stop mirroring (and stop prompting). The playlist itself is left
    // untouched — this only affects the live queue.
    m_queueSnapshotStore->setQueueIdentity(m_queueSnapshotStore->queueId());
    // The "don't ask again" memory was keyed to that playlist; drop it so a future
    // playlist-backed queue starts fresh.
    m_mirrorPromptSuppressedForPlaylist = 0;
    m_rememberedMirrorChoice = PlaylistMirrorChoice::AddToPlaylist;
    refreshQueueSourceDependentUi();
    scheduleQueueStateSave();
}

void MainWindow::openQueuePlaylistDiffDialog()
{
    if (!queueIsPlaylistSourced()) {
        return;
    }
    struct DiffContext {
        QString playlistName;
        QVector<Track> baseTracks;
        QVector<Track> liveTracks;
        QSet<QString> ephemeralIds;
        int playNextBegin = -1;
        int playNextEnd = -1;
        bool liveMirror = false;
        Async::Revision queueRevision = 0;
        Async::Revision playlistRevision = 0;
        QString currentOccurrenceId;
        QVector<QueuePlaylistDiffDialog::RevisionEntry> revisions;
    };
    m_core->queryValue(this, [](AppCore &core) {
        DiffContext ctx;
        const auto *session = core.queueSession();
        const auto *player = core.player();
        ctx.playlistName = session->sourceName();
        ctx.baseTracks = session->basePlaylistTracks();
        ctx.liveTracks = player->queue();
        ctx.ephemeralIds = session->ephemeralOccurrenceIds();
        ctx.playNextBegin = player->queueIndex() >= 0 ? player->queueIndex() + 1 : -1;
        ctx.playNextEnd = player->playNextInsertIndex();
        ctx.liveMirror = session->playlistSyncMode() == PlaylistSyncMode::LiveMirror;
        ctx.queueRevision = player->queueRevision();
        ctx.playlistRevision = session->playlistRevision();
        ctx.currentOccurrenceId = player->currentOccurrenceId();
        for (const auto &rev : session->playlistRevisions()) {
            ctx.revisions.push_back({rev.label, rev.tracks});
        }
        return ctx;
    }, [this](Async::Result<DiffContext> result) {
        if (!result.ok()) return;
        const DiffContext &ctx = *result.value;
        QueuePlaylistDiffDialog::Inputs inputs;
        inputs.playlistName = ctx.playlistName;
        inputs.baseTracks = ctx.baseTracks;
        inputs.liveTracks = ctx.liveTracks;
        inputs.ephemeralOccurrenceIds = ctx.ephemeralIds;
        inputs.playNextBegin = ctx.playNextBegin;
        inputs.playNextEnd = ctx.playNextEnd;
        inputs.liveMirror = ctx.liveMirror;
        inputs.revisions = ctx.revisions;
        inputs.remotePushAvailable = std::any_of(m_extensions.cbegin(), m_extensions.cend(), [](const ExtensionStatus &ext) {
            return extensionCanInvokeActions(ext.state) && ext.granted.contains(QStringLiteral("playlists.write"));
        });

        QueuePlaylistDiffDialog dialog(inputs, this);
        dialog.exec();
        if (dialog.liveMirrorEnabled() != ctx.liveMirror) {
            m_queueSnapshotStore->setPlaylistLiveMirror(dialog.liveMirrorEnabled());
        }
        switch (dialog.outcome()) {
        case QueuePlaylistDiffDialog::Outcome::Cancel:
            return;
        case QueuePlaylistDiffDialog::Outcome::ApplySelected: {
            QVector<Track> target = applySelectedDiffHunks(
                ctx.baseTracks, ctx.liveTracks, dialog.currentDiff(), dialog.selectedHunkIds());
            QVector<Track> extToAdmit;
            QVector<qsizetype> extIndices;
            for (qsizetype i = 0; i < target.size(); ++i) {
                const Track &t = target.at(i);
                if (t.hasServiceSource() && (!t.localCatalogue || t.extensionListingId.isEmpty())) {
                    extToAdmit.push_back(t);
                    extIndices.push_back(i);
                }
            }
            const Async::Revision expectedQueueRev = ctx.queueRevision;
            const Async::Revision expectedPlaylistRev = ctx.playlistRevision;
            auto applyNow = [this, expectedQueueRev, expectedPlaylistRev](QVector<Track> readyTracks) {
                m_core->post([readyTracks = std::move(readyTracks), expectedQueueRev, expectedPlaylistRev](AppCore &core) {
                    const auto status = core.queueSession()->applyTracksToBackingPlaylistFenced(
                        readyTracks, {expectedQueueRev, expectedPlaylistRev});
                    if (status == QueueSession::PreconditionStatus::Ok) {
                        emit core.notice(QStringLiteral("Applied queue changes to playlist"), 3500);
                    } else if (status == QueueSession::PreconditionStatus::StaleQueue
                               || status == QueueSession::PreconditionStatus::StalePlaylist) {
                        emit core.notice(QStringLiteral("Queue or playlist changed while diff was open; reopen to apply"), 4500);
                    }
                });
            };
            if (extToAdmit.isEmpty() || !m_core->environment().selectedHistory) {
                applyNow(target);
            } else {
                m_core->admitExtensionTracks(this, extToAdmit,
                    [receiver = QPointer(this), target, extIndices = std::move(extIndices),
                     applyNow = std::move(applyNow)](AppCore::LocalFileAdmissionResult admitted) mutable {
                        if (!receiver) return;
                        const qsizetype count = std::min(extIndices.size(), admitted.items.size());
                        for (qsizetype k = 0; k < count; ++k) {
                            const auto &it = admitted.items.at(k);
                            if (!it.track) continue;
                            Track &dst = target[extIndices.at(k)];
                            if (!it.track->queueOccurrenceId.isEmpty()
                                && !dst.queueOccurrenceId.isEmpty()
                                && it.track->queueOccurrenceId != dst.queueOccurrenceId) {
                                continue;
                            }
                            dst.localCatalogue = it.track->localCatalogue;
                            dst.extensionListingId = it.track->extensionListingId;
                        }
                        applyNow(std::move(target));
                    });
            }
            return;
        }
        case QueuePlaylistDiffDialog::Outcome::RevertSelected: {
            const QVector<Track> reverted = revertSelectedDiffHunks(
                ctx.baseTracks, ctx.liveTracks, dialog.currentDiff(), dialog.selectedHunkIds());
            const QString currentOccId = !ctx.currentOccurrenceId.isEmpty()
                ? ctx.currentOccurrenceId
                : m_player->currentOccurrenceId();
            int newIndex = -1;
            if (!currentOccId.isEmpty()) {
                for (int i = 0; i < reverted.size(); ++i) {
                    if (reverted.at(i).queueOccurrenceId == currentOccId) { newIndex = i; break; }
                }
            }
            m_player->replaceQueueDerived(reverted, ctx.queueRevision, ctx.playlistRevision, newIndex);
            statusBar()->showMessage(QStringLiteral("Reverted selected changes in queue"), 3000);
            return;
        }
        case QueuePlaylistDiffDialog::Outcome::ResetQueueToPlaylist: {
            const Async::Revision expectedQueueRev = ctx.queueRevision;
            const Async::Revision expectedPlaylistRev = ctx.playlistRevision;
            const QString actor = m_core->actorId();
            m_core->post([expectedQueueRev, expectedPlaylistRev, actor](AppCore &core) {
                const auto status = core.queueSession()->resetQueueToBasePlaylistFenced(
                    {expectedQueueRev, expectedPlaylistRev}, actor);
                if (status == QueueSession::PreconditionStatus::Ok) {
                    emit core.notice(QStringLiteral("Reset queue to backing playlist"), 3000);
                } else if (status == QueueSession::PreconditionStatus::StaleQueue
                           || status == QueueSession::PreconditionStatus::StalePlaylist) {
                    emit core.notice(QStringLiteral("Queue or playlist changed while diff was open; reopen to reset"), 4500);
                }
            });
            return;
        }
        case QueuePlaylistDiffDialog::Outcome::RestoreRevision: {
            const int revIdx = dialog.selectedRevisionIndex();
            if (revIdx < 0 || revIdx >= ctx.revisions.size()) return;
            const QVector<Track> restored = ctx.revisions.at(revIdx).tracks;
            const QString revLabel = QStringLiteral("Restore %1").arg(ctx.revisions.at(revIdx).label);
            const Async::Revision expectedPlaylistRev = ctx.playlistRevision;
            m_core->post([restored, revLabel, expectedPlaylistRev](AppCore &core) {
                const auto status = core.queueSession()->applyTracksToBackingPlaylistFenced(
                    restored, {std::nullopt, expectedPlaylistRev}, revLabel);
                if (status == QueueSession::PreconditionStatus::Ok) {
                    emit core.notice(QStringLiteral("Restored earlier playlist revision"), 3500);
                } else if (status == QueueSession::PreconditionStatus::StalePlaylist) {
                    emit core.notice(QStringLiteral("Playlist changed while diff was open; reopen to restore"), 4500);
                }
            });
            return;
        }
        case QueuePlaylistDiffDialog::Outcome::ForkAsNewPlaylist: {
            const QString name = dialog.forkPlaylistName();
            if (name.isEmpty()) return;
            QVector<Track> tracks = ctx.liveTracks;
            QVector<Track> extToAdmit;
            QVector<qsizetype> extIndices;
            for (qsizetype i = 0; i < tracks.size(); ++i) {
                const Track &t = tracks.at(i);
                if (t.hasServiceSource() && (!t.localCatalogue || t.extensionListingId.isEmpty())) {
                    extToAdmit.push_back(t);
                    extIndices.push_back(i);
                }
            }
            auto forkNow = [this, name](QVector<Track> readyTracks) {
                m_core->post([name, readyTracks = std::move(readyTracks)](AppCore &core) {
                    if (core.queueSession()->forkQueueAsNewPlaylist(name, readyTracks)) {
                        emit core.notice(QStringLiteral("Forked queue as new playlist “%1”").arg(name), 4000);
                    }
                });
            };
            if (extToAdmit.isEmpty() || !m_core->environment().selectedHistory) {
                forkNow(std::move(tracks));
            } else {
                m_core->admitExtensionTracks(this, extToAdmit,
                    [receiver = QPointer(this), tracks = std::move(tracks), extIndices = std::move(extIndices),
                     forkNow = std::move(forkNow)](AppCore::LocalFileAdmissionResult admitted) mutable {
                        if (!receiver) return;
                        const qsizetype count = std::min(extIndices.size(), admitted.items.size());
                        for (qsizetype k = 0; k < count; ++k) {
                            const auto &it = admitted.items.at(k);
                            if (!it.track) continue;
                            Track &dst = tracks[extIndices.at(k)];
                            if (!it.track->queueOccurrenceId.isEmpty()
                                && !dst.queueOccurrenceId.isEmpty()
                                && it.track->queueOccurrenceId != dst.queueOccurrenceId) {
                                continue;
                            }
                            dst.localCatalogue = it.track->localCatalogue;
                            dst.extensionListingId = it.track->extensionListingId;
                        }
                        forkNow(std::move(tracks));
                    });
            }
            return;
        }
        case QueuePlaylistDiffDialog::Outcome::PushToRemote: {
            const QVector<Track> target = dialog.selectedHunkIds().isEmpty()
                ? ctx.liveTracks
                : applySelectedDiffHunks(ctx.baseTracks, ctx.liveTracks, dialog.currentDiff(), dialog.selectedHunkIds());
            pushTracksToRemotePlaylist(ctx.playlistName, target);
            return;
        }
        }
    });
}

void MainWindow::refreshExtensionQueueCapabilities()
{
    QVector<QPair<QString, QString>> radioProviders;
    QSet<QString> feedbackProviders;
    bool anyReadyExtension = false;
    QStringList artSigParts;
    artSigParts.reserve(m_extensions.size());
    for (const ExtensionStatus &ext : m_extensions) {
        QStringList activeConns;
        for (const auto &conn : ext.connections) {
            if (!conn.retired) activeConns.append(conn.ref.id);
        }
        artSigParts.append(QStringLiteral("%1:%2:%3").arg(ext.id).arg(static_cast<int>(ext.state)).arg(activeConns.join(QLatin1Char(','))));
        if (!extensionCanInvokeActions(ext.state)) continue;
        anyReadyExtension = true;
        if (ext.granted.contains(QStringLiteral("radio"))) {
            radioProviders.push_back({ext.id, ext.name});
        }
        if (ext.granted.contains(QStringLiteral("playlists.write"))) {
            feedbackProviders.insert(ext.id);
        }
    }
    const QString artSig = artSigParts.join(QLatin1Char(';'));
    const bool artStateChanged = artSig != m_lastExtensionArtTriggerSig;
    m_lastExtensionArtTriggerSig = artSig;
    const bool retryArt = anyReadyExtension || artStateChanged;

    if (m_queueScreen != nullptr) {
        m_queueScreen->setExtensionRadioProviders(radioProviders);
        m_queueScreen->setExtensionFeedbackProviders(feedbackProviders);
        if (retryArt) {
            for (auto *table : m_queueScreen->findChildren<QueueTable *>()) {
                table->clearMissingExtensionArtwork();
            }
        }
    }
    if (m_rightSidebar != nullptr) {
        for (auto *table : m_rightSidebar->findChildren<QueueTable *>()) {
            table->setExtensionRadioProviders(radioProviders);
            table->setExtensionFeedbackProviders(feedbackProviders);
            if (retryArt) table->clearMissingExtensionArtwork();
            disconnect(table, &QueueTable::startExtensionRadioRequested, this, &MainWindow::startExtensionRadioFromTrack);
            disconnect(table, &QueueTable::extensionTrackFeedbackRequested, this, &MainWindow::sendExtensionTrackFeedback);
            connect(table, &QueueTable::startExtensionRadioRequested, this, &MainWindow::startExtensionRadioFromTrack);
            connect(table, &QueueTable::extensionTrackFeedbackRequested, this, &MainWindow::sendExtensionTrackFeedback);
        }
    }
    if (retryArt && m_trackTable != nullptr) {
        m_trackTable->clearMissingExtensionArtwork();
    }
}

void MainWindow::startExtensionRadioFromTrack(const QString &extensionId, const Track &seedTrack)
{
    startExtensionRadioFromTrackImpl(extensionId, seedTrack, /*appendOnly=*/false);
}

void MainWindow::startExtensionRadioFromTrackImpl(const QString &extensionId, const Track &seedTrack, bool appendOnly)
{
    if (!appendOnly) {
        statusBar()->showMessage(QStringLiteral("Starting extension radio..."), 3000);
    }
    const QString seedPath = seedTrack.path;
    QPointer<MainWindow> guard(this);
    m_core->post([guard, extensionId, seedTrack, seedPath, appendOnly](AppCore &core) mutable {
        QString accountPin;
        QString itemId;
        if (seedTrack.hasServiceSource()) {
            const auto route = core.serviceRouting()->routeTrack(seedTrack, ServiceRoutingTable::TrackUse::ExtensionAction);
            if (route.status != ServiceRouteResult::Status::Routed) {
                QMetaObject::invokeMethod(guard, [guard, appendOnly, message = route.message] {
                    if (!guard) return;
                    if (appendOnly) guard->m_autoplayTopUpInFlight = false;
                    else guard->statusBar()->showMessage(message, 5000);
                }, Qt::QueuedConnection);
                return;
            }
            if (const auto ref = MediaRef::fromUri(route.uri); ref && ref->extensionId == extensionId) {
                accountPin = route.connectionId;
                itemId = ref->item;
            }
        }
        ExtensionRadioSeed seed = core.extensionHost()->radioSeedFromTrack(extensionId, seedTrack, accountPin);
        if (!itemId.isEmpty()) {
            seed.kind = QStringLiteral("item");
            seed.id = itemId;
        }
        core.extensionHost()->startExtensionRadio(extensionId, seed, {},
            [guard, extensionId, seedPath, appendOnly](Async::Result<ExtensionRadioPage> result) {
                QMetaObject::invokeMethod(guard, [guard, extensionId, seedPath, appendOnly, result = std::move(result)]() mutable {
                    if (!guard) return;
                    if (appendOnly) {
                        guard->m_autoplayTopUpInFlight = false;
                    }
                    if (!result.ok() || result.value->tracks.isEmpty()) {
                        if (!appendOnly) {
                            guard->statusBar()->showMessage(result.error.message.isEmpty()
                                ? QStringLiteral("Extension radio returned no tracks")
                                : result.error.message, 5000);
                        }
                        return;
                    }
                    const auto &page = *result.value;
                    if (!page.accountPin.isEmpty()) {
                        const auto extension = guard->m_core->serviceRouting()->extension(extensionId);
                        if (!extension || extension->activeConnectionId != page.accountPin) return;
                    }
                    guard->m_activeExtensionRadio = ActiveExtensionRadio{
                        extensionId, page.sessionId, page.title, page.chips, page.nextCursor, false, page.accountPin
                    };
                    if (guard->m_queueScreen != nullptr) {
                        guard->m_queueScreen->setExtensionRadioState(
                            true, page.title, page.chips, !page.nextCursor.isEmpty());
                    }
                    const auto snap = guard->m_core->snapshot();
                    const bool keepPlaying = !seedPath.isEmpty()
                        && snap.hasSource
                        && snap.state != PlaybackBackend::State::Stopped
                        && snap.currentTrack.path == seedPath;
                    if (keepPlaying || appendOnly) {
                        QVector<Track> tail;
                        tail.reserve(page.tracks.size());
                        QSet<QString> recentPaths;
                        if (appendOnly) {
                            const int startTail = std::max(0, static_cast<int>(snap.queue.tracks.size()) - 50);
                            for (int i = startTail; i < snap.queue.tracks.size(); ++i) {
                                recentPaths.insert(snap.queue.tracks.at(i).path);
                            }
                        }
                        bool strippedLeadingSeed = false;
                        for (const Track &t : page.tracks) {
                            if (!strippedLeadingSeed && t.path == seedPath) {
                                strippedLeadingSeed = true;
                                continue;
                            }
                            if (appendOnly && recentPaths.contains(t.path)) {
                                continue;
                            }
                            tail.append(t);
                        }
                        guard->m_core->post([tail = std::move(tail), appendOnly](AppCore &c) mutable {
                            c.hydrateExtensionTracks(tail);
                            if (c.queueSession()) {
                                if (!appendOnly) {
                                    c.queueSession()->pushQueueSnapshotToBacklog(
                                        c.queueSession()->captureCurrentQueueSnapshot(QStringLiteral("radio")));
                                }
                                c.queueSession()->markQueueAsSpontaneous();
                                c.queueSession()->setPlaylistMirrorSuppressed(true);
                            }
                            if (c.player()) {
                                if (!appendOnly) {
                                    c.player()->clearKeepingCurrent();
                                }
                                if (!tail.isEmpty()) {
                                    c.player()->injectTracks(tail);
                                }
                            }
                            if (c.queueSession()) {
                                c.queueSession()->setPlaylistMirrorSuppressed(false);
                            }
                            c.scheduleExtensionQueueBackfill();
                        });
                        guard->updateQueueLoadMoreState();
                        if (!tail.isEmpty()) {
                            guard->statusBar()->showMessage(appendOnly
                                ? QStringLiteral("Autoplay added %1 upcoming tracks").arg(tail.size())
                                : (page.title.isEmpty()
                                    ? QStringLiteral("Started extension radio (%1 upcoming tracks)").arg(tail.size())
                                    : QStringLiteral("%1 (%2 upcoming tracks)").arg(page.title).arg(tail.size())), 4000);
                        }
                        return;
                    }
                    QScopedValueRollback settingRadio(guard->m_settingExtensionRadioQueue, true);
                    guard->replaceQueueWithTracks(page.tracks, 0, QStringLiteral("queue"), 0, page.title);
                    guard->updateQueueLoadMoreState();
                    guard->statusBar()->showMessage(page.title.isEmpty()
                        ? QStringLiteral("Started extension radio (%1 tracks)").arg(page.tracks.size())
                        : QStringLiteral("%1 (%2 tracks)").arg(page.title).arg(page.tracks.size()), 4000);
                }, Qt::QueuedConnection);
            }, accountPin);
    });
}

void MainWindow::tuneActiveExtensionRadio(const QString &chipId)
{
    if (!m_activeExtensionRadio) return;
    const QString extId = m_activeExtensionRadio->extensionId;
    const QString sessionId = m_activeExtensionRadio->sessionId;
    const QString accountPin = m_activeExtensionRadio->accountPin;
    QPointer<MainWindow> guard(this);
    m_core->post([guard, extId, sessionId, chipId, accountPin](AppCore &core) {
        core.extensionHost()->tuneExtensionRadio(extId, sessionId, chipId,
            [guard, extId, sessionId, accountPin](Async::Result<ExtensionRadioPage> result) {
                QMetaObject::invokeMethod(guard, [guard, extId, sessionId, accountPin, result = std::move(result)]() mutable {
                    if (!guard || !guard->m_activeExtensionRadio
                        || guard->m_activeExtensionRadio->extensionId != extId
                        || guard->m_activeExtensionRadio->sessionId != sessionId
                        || guard->m_activeExtensionRadio->accountPin != accountPin) return;
                    if (!result.ok()) {
                        guard->statusBar()->showMessage(result.error.message.isEmpty()
                            ? QStringLiteral("Failed to retune extension radio")
                            : result.error.message, 5000);
                        return;
                    }
                    const auto &page = *result.value;
                    if (!page.title.isEmpty()) guard->m_activeExtensionRadio->title = page.title;
                    if (!page.chips.isEmpty()) guard->m_activeExtensionRadio->chips = page.chips;
                    guard->m_activeExtensionRadio->nextCursor = page.nextCursor;
                    guard->m_activeExtensionRadio->loadingMore = false;
                    if (guard->m_queueScreen != nullptr) {
                        guard->m_queueScreen->setExtensionRadioState(
                            true, guard->m_activeExtensionRadio->title,
                            guard->m_activeExtensionRadio->chips, !page.nextCursor.isEmpty());
                    }
                    guard->updateQueueLoadMoreState();
                    // Replace only upcoming unplayed tracks after the current playing row so playback stays uninterrupted.
                    const int currentIdx = guard->m_player->queueIndex();
                    const int total = static_cast<int>(guard->m_player->queue().size());
                    if (currentIdx >= 0 && currentIdx + 1 < total) {
                        QVector<int> trailing;
                        trailing.reserve(total - (currentIdx + 1));
                        for (int r = currentIdx + 1; r < total; ++r) trailing.push_back(r);
                        guard->m_player->removeRows(trailing);
                    }
                    if (!page.tracks.isEmpty()) {
                        guard->m_player->injectTracks(page.tracks);
                    }
                    guard->statusBar()->showMessage(QStringLiteral("Updated upcoming radio picks"), 3000);
                }, Qt::QueuedConnection);
            }, accountPin);
    });
}

void MainWindow::loadMoreExtensionRadio()
{
    if (!m_activeExtensionRadio || m_activeExtensionRadio->nextCursor.isEmpty()
        || m_activeExtensionRadio->loadingMore) return;
    m_activeExtensionRadio->loadingMore = true;
    updateQueueLoadMoreState();
    const QString extId = m_activeExtensionRadio->extensionId;
    const QString sessionId = m_activeExtensionRadio->sessionId;
    const QString cursor = m_activeExtensionRadio->nextCursor;
    const QString accountPin = m_activeExtensionRadio->accountPin;
    QPointer<MainWindow> guard(this);
    m_core->post([guard, extId, sessionId, cursor, accountPin](AppCore &core) {
        core.extensionHost()->nextExtensionRadio(extId, sessionId, cursor,
            [guard, extId, sessionId, accountPin](Async::Result<ExtensionRadioPage> result) {
                QMetaObject::invokeMethod(guard, [guard, extId, sessionId, accountPin, result = std::move(result)]() mutable {
                    if (!guard || !guard->m_activeExtensionRadio
                        || guard->m_activeExtensionRadio->extensionId != extId
                        || guard->m_activeExtensionRadio->sessionId != sessionId
                        || guard->m_activeExtensionRadio->accountPin != accountPin) return;
                    guard->m_activeExtensionRadio->loadingMore = false;
                    if (!result.ok()) {
                        guard->updateQueueLoadMoreState();
                        guard->statusBar()->showMessage(result.error.message, 5000);
                        return;
                    }
                    const auto &page = *result.value;
                    guard->m_activeExtensionRadio->nextCursor = page.nextCursor;
                    if (guard->m_queueScreen != nullptr) {
                        guard->m_queueScreen->setExtensionRadioState(
                            true, guard->m_activeExtensionRadio->title,
                            guard->m_activeExtensionRadio->chips, !page.nextCursor.isEmpty());
                    }
                    guard->updateQueueLoadMoreState();
                    if (!page.tracks.isEmpty()) {
                        guard->m_player->injectTracks(page.tracks);
                    }
                }, Qt::QueuedConnection);
            }, accountPin);
    });
}

void MainWindow::dismissActiveExtensionRadio()
{
    m_activeExtensionRadio.reset();
    if (m_queueScreen != nullptr) {
        m_queueScreen->setExtensionRadioState(false, {}, {}, false);
    }
    updateQueueLoadMoreState();
}

void MainWindow::updateQueueLoadMoreState()
{
    const auto snap = m_core ? m_core->snapshot() : PlayerSnapshot{};
    const bool radioHasMore = m_activeExtensionRadio && !m_activeExtensionRadio->nextCursor.isEmpty();
    const bool radioLoading = m_activeExtensionRadio && m_activeExtensionRadio->loadingMore;
    const bool hasMore = radioHasMore || snap.dynamicQueueHasMore;
    const bool loading = radioLoading || snap.dynamicQueueLoading;
    const bool dynamicFeed = radioHasMore || snap.dynamicQueueIsGenerated;
    if (m_rightSidebar != nullptr) {
        m_rightSidebar->setLoadMoreState(hasMore, loading, dynamicFeed);
    }
    if (m_queueScreen != nullptr) {
        m_queueScreen->setLoadMoreState(hasMore, loading, dynamicFeed);
    }
}

void MainWindow::requestMoreQueueTracks()
{
    if (m_activeExtensionRadio && !m_activeExtensionRadio->nextCursor.isEmpty()) {
        loadMoreExtensionRadio();
        return;
    }
    if (m_core) {
        m_core->post([](AppCore &core) { core.requestMoreDynamicQueueTracks(); });
    }
}

void MainWindow::setQueueAutoplay(bool enabled, bool fromUi)
{
    const bool changed = (m_queueAutoplay != enabled);
    m_queueAutoplay = enabled;
    if (m_rightSidebar != nullptr) {
        m_rightSidebar->setAutoplayEnabled(enabled);
    }
    if (m_queueScreen != nullptr) {
        m_queueScreen->setAutoplayEnabled(enabled);
    }
    if (fromUi && m_core) {
        m_core->post([enabled](AppCore &core) { core.setQueueAutoplay(enabled); });
    }
    if (enabled && (changed || fromUi)) {
        maybeAutoplayQueueTopUp();
    }
}

void MainWindow::maybeAutoplayQueueTopUp()
{
    if (!m_queueAutoplay || !m_core || !m_player) return;
    const auto snap = m_core->snapshot();
    if (snap.state != PlaybackBackend::State::Playing) return;
    if (snap.repeatMode != RepeatMode::Off) return;
    const int total = static_cast<int>(snap.queue.tracks.size());
    const int index = snap.queue.currentIndex;
    if (index < 0 || index >= total) return;

    if (m_activeExtensionRadio) {
        if (!m_activeExtensionRadio->nextCursor.isEmpty() && !m_activeExtensionRadio->loadingMore
            && (total - 1 - index) <= 2) {
            loadMoreExtensionRadio();
        }
        return;
    }
    if (snap.dynamicQueueHasMore || snap.radioActive || snap.radioLoading || m_autoplayTopUpInFlight) {
        return;
    }
    if (index != total - 1) {
        return;
    }

    const Track &current = snap.queue.tracks.at(index);
    if (current.path.isEmpty()) return;
    const QString seedKey = QString::number(snap.queue.revision) + QLatin1Char('|') + current.path;
    if (seedKey == m_autoplayLastSeedKey) return;
    m_autoplayLastSeedKey = seedKey;

    if (current.hasServiceSource()) {
        const auto route = m_core->serviceRouting()->routeTrack(current, ServiceRoutingTable::TrackUse::ExtensionAction);
        if (route.status == ServiceRouteResult::Status::Routed && !route.extensionId.isEmpty()) {
            const bool canRadio = std::ranges::any_of(m_extensions, [&](const ExtensionStatus &ext) {
                return ext.id == route.extensionId && extensionCanInvokeActions(ext.state)
                    && ext.granted.contains(QStringLiteral("radio"));
            });
            if (canRadio) {
                m_autoplayTopUpInFlight = true;
                startExtensionRadioFromTrackImpl(route.extensionId, current, /*appendOnly=*/true);
            }
        }
        return;
    }

    const QString path = current.path;
    m_core->post([path](AppCore &core) {
        core.startRadio(QStringList{path}, /*preserveQueueHistory=*/true);
    });
}

void MainWindow::fetchExtensionTrackThumbnail(const Track &track, std::function<void(QImage)> done)
{
    if (!done || !m_core || track.extensionArtworkRef.isEmpty()) {
        if (done) done({});
        return;
    }
    const auto routing = m_core->serviceRouting();
    const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
    if (route.status != ServiceRouteResult::Status::Routed || route.extensionId.isEmpty()) {
        done({});
        return;
    }
    const QString extId = route.extensionId;
    const QString connId = routing->artworkConnection(route);
    const QString artRef = track.extensionArtworkRef;
    const QString sha256 = track.extensionArtworkSha256;

    if (sha256.size() == 64 && m_artworkCache) {
        const QPointer<MainWindow> guard(this);
        m_core->post([guard, extId, connId, artRef, sha256, done = std::move(done)](AppCore &core) mutable {
            const auto key = core.extensionHost()->trackThumbnailCacheKey(
                extId, connId, artRef, sha256, ExtensionArtwork::playbackSize);
            if (!guard) return;
            if (key) {
                QMetaObject::invokeMethod(guard, [guard, extId, connId, artRef, sha256, key = *key,
                                                  done = std::move(done)]() mutable {
                    if (!guard) return;
                    if (!guard->m_artworkCache) {
                        guard->requestExtensionTrackThumbnailFromHost(extId, connId, artRef, sha256, std::move(done));
                        return;
                    }
                    const quint64 token = ++guard->m_thumbCacheToken;
                    guard->m_pendingThumbLookups.insert(token, {extId, connId, artRef, sha256, std::move(done)});
                    guard->m_artworkCache->lookupExtensionRendition(guard->m_thumbCacheRoute, token, key);
                }, Qt::QueuedConnection);
                return;
            }
            core.extensionHost()->requestTrackThumbnail(extId, connId, artRef,
                [guard, done = std::move(done)](QByteArray rgba, int side,
                                                std::optional<ExtensionArtwork::CacheKey> admission) mutable {
                    if (!guard) return;
                    QMetaObject::invokeMethod(guard, [guard, rgba = std::move(rgba), side,
                                                      admission = std::move(admission),
                                                      done = std::move(done)]() mutable {
                        if (!guard || !done) return;
                        QImage image;
                        if (side > 0 && rgba.size() == side * side * 4) {
                            image = QImage(reinterpret_cast<const uchar *>(rgba.constData()),
                                           side, side, QImage::Format_RGBA8888).copy();
                        }
                        if (!image.isNull() && guard->m_artworkCache && admission) {
                            guard->m_artworkCache->storeExtensionRenditionRgba(*admission, side, rgba);
                        }
                        done(std::move(image));
                    }, Qt::QueuedConnection);
                }, sha256, ExtensionArtwork::playbackSize);
        });
        return;
    }

    requestExtensionTrackThumbnailFromHost(extId, connId, artRef, sha256, std::move(done));
}

void MainWindow::onExtensionThumbCacheReady(QUuid route, quint64 token, ArtworkImage cached)
{
    if (route != m_thumbCacheRoute) return;
    const auto it = m_pendingThumbLookups.find(token);
    if (it == m_pendingThumbLookups.end()) return;
    PendingThumbCacheLookup pending = std::move(it.value());
    m_pendingThumbLookups.erase(it);
    if (!pending.done) return;
    if (!cached.isNull()) {
        pending.done(artworkImageToQImage(cached));
        return;
    }
    requestExtensionTrackThumbnailFromHost(pending.extId, pending.connId, pending.artRef, pending.sha256,
                                           std::move(pending.done));
}

void MainWindow::requestExtensionTrackThumbnailFromHost(const QString &extId, const QString &connId,
                                                        const QString &artRef, const QString &sha256,
                                                        std::function<void(QImage)> done)
{
    if (!done || !m_core) {
        if (done) done({});
        return;
    }
    const QPointer<MainWindow> guard(this);
    m_core->post([guard, extId, connId, artRef, sha256, done = std::move(done)](AppCore &core) mutable {
        core.extensionHost()->requestTrackThumbnail(extId, connId, artRef,
            [guard, done = std::move(done)](QByteArray rgba, int side,
                                            std::optional<ExtensionArtwork::CacheKey> admission) mutable {
                if (!guard) return;
                QMetaObject::invokeMethod(guard, [guard, rgba = std::move(rgba), side,
                                                  admission = std::move(admission),
                                                  done = std::move(done)]() mutable {
                    if (!guard || !done) return;
                    QImage image;
                    if (side > 0 && rgba.size() == side * side * 4) {
                        image = QImage(reinterpret_cast<const uchar *>(rgba.constData()),
                                       side, side, QImage::Format_RGBA8888).copy();
                    }
                    if (!image.isNull() && guard->m_artworkCache && admission) {
                        guard->m_artworkCache->storeExtensionRenditionRgba(*admission, side, rgba);
                    }
                    done(std::move(image));
                }, Qt::QueuedConnection);
            }, sha256, ExtensionArtwork::playbackSize);
    });
}

QHash<QString, std::pair<int, QString>> MainWindow::lookupExtensionTrackRatings(const QVector<Track> &tracks) const
{
    QHash<QString, std::pair<int, QString>> result;
    if (tracks.isEmpty() || !m_core) return result;
    const auto &selectedHistory = m_core->environment().selectedHistory;
    if (!selectedHistory) return result;
    const auto core = muzaiten::domain::CoreStore::open(selectedHistory->corePath());
    if (!core) return result;
    const auto install = core->installation();
    if (!install || install->listener.empty()) return result;

    QHash<QString, std::string> keyToRec;
    std::vector<std::string> subjects;
    subjects.reserve(static_cast<std::size_t>(tracks.size()));
    const auto routing = m_core->serviceRouting();
    for (const Track &track : tracks) {
        if (!track.hasServiceSource()) continue;
        const QString key = trackFlagCacheKey(track, routing.get());
        if (key.isEmpty() || keyToRec.contains(key)) continue;
        const auto match = resolveExtensionObservation(*core, *routing, track);
        if (!match.found()) continue;
        std::string canonical = match.recordingId;
        if (const auto canon = core->canonical(muzaiten::domain::AliasRelation::SameAs, canonical);
            canon && !canon->canonical.empty()) {
            canonical = canon->canonical;
        }
        keyToRec.insert(key, canonical);
        subjects.push_back(canonical);
    }
    if (subjects.empty()) return result;
    const auto ratings = core->activeRatings(install->listener, subjects);
    if (!ratings || ratings->size() != subjects.size()) return result;
    std::unordered_map<std::string, int> recToRating;
    recToRating.reserve(subjects.size());
    for (std::size_t i = 0; i < subjects.size(); ++i) {
        const auto &r = ratings->at(i);
        const int val = (r.state == muzaiten::domain::PersonalState::Set && r.score)
            ? static_cast<int>(*r.score)
            : Rating::unset;
        recToRating.emplace(subjects[i], val);
    }
    for (auto it = keyToRec.cbegin(); it != keyToRec.cend(); ++it) {
        const auto rIt = recToRating.find(it.value());
        const int val = rIt != recToRating.end() ? rIt->second : Rating::unset;
        result.insert(it.key(), {val, QString::fromStdString(it.value())});
    }
    return result;
}

void MainWindow::sendExtensionTrackFeedback(const QString &extensionId, const QString &itemKey, const QString &feedback)
{
    QPointer<MainWindow> guard(this);
    m_core->post([guard, extensionId, itemKey, feedback](AppCore &core) {
        core.extensionHost()->sendTrackFeedback(extensionId, itemKey, feedback,
            [guard, feedback](Async::Result<ExtensionTrackFeedbackResult> result) {
                QMetaObject::invokeMethod(guard, [guard, feedback, result = std::move(result)]() {
                    if (!guard) return;
                    if (!result.ok()) {
                        guard->statusBar()->showMessage(result.error.message.isEmpty()
                            ? QStringLiteral("Failed to send feedback")
                            : result.error.message, 5000);
                        return;
                    }
                    guard->statusBar()->showMessage(feedback == QStringLiteral("like")
                        ? QStringLiteral("Liked track on service")
                        : feedback == QStringLiteral("dislike")
                            ? QStringLiteral("Disliked track on service")
                            : QStringLiteral("Cleared track feedback on service"), 3000);
                }, Qt::QueuedConnection);
            });
    });
}

void MainWindow::pushTracksToRemotePlaylist(const QString &suggestedTitle, const QVector<Track> &tracks)
{
    QVector<QPair<QString, QString>> providers;
    for (const ExtensionStatus &ext : m_extensions) {
        if (extensionCanInvokeActions(ext.state) && ext.granted.contains(QStringLiteral("playlists.write"))) {
            providers.push_back({ext.id, ext.name});
        }
    }
    if (providers.isEmpty()) return;
    QString extId = providers.first().first;
    if (providers.size() > 1) {
        QStringList labels;
        for (const auto &[id, name] : providers) labels << name;
        bool ok = false;
        const QString picked = QInputDialog::getItem(this, QStringLiteral("Push to remote playlist"),
                                                     QStringLiteral("Extension:"), labels, 0, false, &ok);
        if (!ok) return;
        const int idx = static_cast<int>(labels.indexOf(picked));
        if (idx < 0) return;
        extId = providers.at(idx).first;
    }
    QPointer<MainWindow> guard(this);
    m_core->post([guard, extId, suggestedTitle, tracks](AppCore &core) {
        const auto showFailure = [guard](QString message) {
            QMetaObject::invokeMethod(guard, [guard, message = std::move(message)] {
                if (guard) guard->statusBar()->showMessage(message, 5000);
            }, Qt::QueuedConnection);
        };
        QStringList itemKeys;
        QString accountPin;
        const auto routing = core.serviceRouting();
        for (const Track &track : tracks) {
            if (!track.hasServiceSource()) continue;
            const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
            if (route.extensionId != extId) continue;
            if (route.status != ServiceRouteResult::Status::Routed) return showFailure(route.message);
            const auto ref = MediaRef::fromUri(route.uri);
            if (!ref) continue;
            itemKeys.push_back(ref->item);
            if (!route.connectionId.isEmpty()) accountPin = route.connectionId;
        }
        if (itemKeys.isEmpty())
            return showFailure(QStringLiteral("No tracks from the selected extension in queue to push"));
        if (accountPin.isEmpty()) {
            if (const auto extension = routing->extension(extId)) accountPin = extension->activeConnectionId;
        }
        core.extensionHost()->listExtensionPlaylists(extId, {},
            [guard, extId, suggestedTitle, itemKeys, accountPin](Async::Result<ExtensionPlaylistList> result) {
                QMetaObject::invokeMethod(guard, [guard, extId, suggestedTitle, itemKeys, accountPin, result = std::move(result)]() {
                    if (!guard) return;
                    if (!result.ok()) {
                        guard->statusBar()->showMessage(result.error.message, 5000);
                        return;
                    }
                    QStringList choices{QStringLiteral("Create new remote playlist…")};
                    QVector<ExtensionPlaylistSummary> editable;
                    for (const auto &pl : result.value->playlists) {
                        if (pl.editable) {
                            editable.push_back(pl);
                            choices << pl.title;
                        }
                    }
                    bool ok = false;
                    const QString picked = QInputDialog::getItem(guard, QStringLiteral("Push to remote playlist"),
                                                                 QStringLiteral("Target playlist:"), choices, 0, false, &ok);
                    if (!ok) return;
                    const int idx = static_cast<int>(choices.indexOf(picked));
                    if (idx == 0) {
                        const QString title = QInputDialog::getText(guard, QStringLiteral("New remote playlist"),
                                                                    QStringLiteral("Title:"), QLineEdit::Normal,
                                                                    suggestedTitle.isEmpty() ? QStringLiteral("Muzaiten Queue") : suggestedTitle,
                                                                    &ok).trimmed();
                        if (!ok || title.isEmpty()) return;
                        ExtensionPlaylistDiffOp createOp;
                        createOp.op = QStringLiteral("create");
                        createOp.title = title;
                        createOp.items = itemKeys;
                        guard->m_core->post([guard, extId, createOp, accountPin](AppCore &c) {
                            c.extensionHost()->applyExtensionPlaylistDiff(extId, {}, {}, {createOp},
                                [guard, title = createOp.title](Async::Result<ExtensionPlaylistApplyResult> applyRes) {
                                    QMetaObject::invokeMethod(guard, [guard, title, applyRes = std::move(applyRes)]() {
                                        if (!guard) return;
                                        guard->statusBar()->showMessage(applyRes.ok()
                                            ? QStringLiteral("Created remote playlist “%1”").arg(title)
                                            : applyRes.error.message, 5000);
                                    }, Qt::QueuedConnection);
                                }, accountPin);
                        });
                        return;
                    }
                    const auto &target = editable.at(idx - 1);
                    guard->m_core->post([guard, extId, targetId = target.id, targetTitle = target.title, itemKeys, accountPin](AppCore &c) {
                        c.extensionHost()->readExtensionPlaylist(extId, targetId, {},
                            [guard, extId, targetId, targetTitle, itemKeys, accountPin, host = c.extensionHost()]
                            (Async::Result<ExtensionPlaylistDetail> readRes) {
                                if (!readRes.ok()) {
                                    QMetaObject::invokeMethod(guard, [guard, msg = readRes.error.message]() {
                                        if (guard) guard->statusBar()->showMessage(msg, 5000);
                                    }, Qt::QueuedConnection);
                                    return;
                                }
                                QVector<ExtensionPlaylistDiffOp> ops;
                                QSet<QString> existingItems;
                                for (const auto &it : readRes.value->items) existingItems.insert(it.item);
                                for (const QString &item : itemKeys) {
                                    if (!existingItems.contains(item)) {
                                        ExtensionPlaylistDiffOp addOp;
                                        addOp.op = QStringLiteral("add");
                                        addOp.item = item;
                                        ops.push_back(std::move(addOp));
                                        existingItems.insert(item);
                                    }
                                }
                                if (ops.isEmpty()) {
                                    QMetaObject::invokeMethod(guard, [guard, targetTitle]() {
                                        if (guard) guard->statusBar()->showMessage(QStringLiteral("Remote playlist “%1” is already up to date").arg(targetTitle), 4000);
                                    }, Qt::QueuedConnection);
                                    return;
                                }
                                host->applyExtensionPlaylistDiff(extId, targetId, readRes.value->revision, ops,
                                    [guard, targetTitle](Async::Result<ExtensionPlaylistApplyResult> applyRes) {
                                        QMetaObject::invokeMethod(guard, [guard, targetTitle, applyRes = std::move(applyRes)]() {
                                            if (!guard) return;
                                            guard->statusBar()->showMessage(applyRes.ok()
                                                ? QStringLiteral("Pushed changes to remote playlist “%1”").arg(targetTitle)
                                                : applyRes.error.message, 5000);
                                        }, Qt::QueuedConnection);
                                    }, accountPin);
                            }, accountPin);
                    });
                }, Qt::QueuedConnection);
            }, accountPin);
    });
}

PlaylistMirrorChoice MainWindow::promptPlaylistMirror(int trackCount)
{
    // "Don't ask again" stays in effect only while the same playlist backs the
    // queue, and replays whichever button the user ticked it on — so "Queue only"
    // keeps queueing and "Add to playlist" keeps saving, instead of always saving.
    if (m_mirrorPromptSuppressedForPlaylist == m_queueSnapshotStore->sourcePlaylistId()) {
        return m_rememberedMirrorChoice;
    }

    const QString playlist = m_queueSnapshotStore->sourceName().isEmpty()
        ? QStringLiteral("the current playlist")
        : QStringLiteral("“%1”").arg(m_queueSnapshotStore->sourceName());
    QMessageBox box(this);
    box.setIcon(QMessageBox::Question);
    box.setWindowTitle(QStringLiteral("Add to playlist queue"));
    box.setText(QStringLiteral("The queue is mirroring %1.").arg(playlist));
    box.setInformativeText(trackCount == 1
        ? QStringLiteral("Adding this track to the queue will also save it to the playlist. "
                         "Add it to the queue only instead?")
        : QStringLiteral("Adding these %1 tracks to the queue will also save them to the playlist. "
                         "Add them to the queue only instead?").arg(trackCount));
    QPushButton *addToPlaylist = box.addButton(QStringLiteral("Add to playlist"), QMessageBox::AcceptRole);
    QPushButton *queueOnly = box.addButton(QStringLiteral("Queue only (don't save)"), QMessageBox::ActionRole);
    box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(addToPlaylist);
    auto *dontAsk = new QCheckBox(QStringLiteral("Don't ask again while this playlist is the queue"), &box);
    box.setCheckBox(dontAsk);
    box.exec();

    QAbstractButton *clicked = box.clickedButton();
    if (clicked == nullptr || (clicked != addToPlaylist && clicked != queueOnly)) {
        return PlaylistMirrorChoice::Cancel;
    }
    const PlaylistMirrorChoice choice = clicked == queueOnly
        ? PlaylistMirrorChoice::QueueOnly
        : PlaylistMirrorChoice::AddToPlaylist;
    if (dontAsk->isChecked()) {
        m_mirrorPromptSuppressedForPlaylist = m_queueSnapshotStore->sourcePlaylistId();
        m_rememberedMirrorChoice = choice;
    }
    return choice;
}

void MainWindow::enqueueTracksFromMenu(const QVector<Track> &tracks, QueueAddMode mode, bool temporary)
{
    validateCatalogueTracks(tracks, [this, mode, temporary](QVector<Track> current) {
        if (std::ranges::any_of(current, [](const Track &track) {
            return track.localFile && track.sampleRateHz <= 0 && track.channels <= 0;
        })) {
            statusBar()->showMessage(QStringLiteral("Read the selected files' metadata before queuing them"), 5000);
            return;
        }
        enqueueValidatedTracks(current, mode, temporary);
    });
}

void MainWindow::enqueueValidatedTracks(const QVector<Track> &tracks, QueueAddMode mode, bool temporary)
{
    if (tracks.isEmpty()) {
        return;
    }
    const bool coreRows = std::ranges::any_of(tracks, [](const Track &track) { return track.localFile || track.localCatalogue; });
    bool suppressMirror = temporary || (coreRows && !m_libraryReader->readsLocalCatalogue());
    if (!suppressMirror && queueIsPlaylistSourced() && m_queueSnapshotStore->playlistLiveMirror()
        && !m_libraryReader->readsLocalCatalogue()) {
        switch (promptPlaylistMirror(static_cast<int>(tracks.size()))) {
        case PlaylistMirrorChoice::Cancel:
            return;
        case PlaylistMirrorChoice::QueueOnly:
            suppressMirror = true;
            break;
        case PlaylistMirrorChoice::AddToPlaylist:
            break;
        }
    }
    m_queueSnapshotStore->setPlaylistMirrorSuppressed(suppressMirror);
    enqueueTracksFromUi(tracks, mode);
    m_queueSnapshotStore->setPlaylistMirrorSuppressed(false);
}

quint64 MainWindow::beginQueueReplaceIntent()
{
    const quint64 revision = ++(*m_queueReplaceRevision);
    if (m_playlistView != nullptr) {
        m_playlistView->supersedePendingPlay();
    }
    return revision;
}

void MainWindow::replaceQueueWithTracks(const QVector<Track> &tracks, int playIndex, const QString &sourceKind,
                                       qint64 playlistId, const QString &sourceName, const QString &coreId)
{
    beginQueueReplaceIntent();
    QVector<Track> playable = playableTracks(tracks, &playIndex);
    if (playable.isEmpty()) return;
    snapshotCurrentQueueAsPrevious();
    m_queueSnapshotStore->setQueueIdentity(newQueueIdentity(), sourceKind, playlistId, sourceName, coreId);
    if (sourceKind == QStringLiteral("playlist")) {
        m_queueSnapshotStore->setBasePlaylistTracks(playable);
    }
    m_player->replaceAndPlay(playable, std::clamp(playIndex, 0, static_cast<int>(playable.size()) - 1));
}


void MainWindow::restorePreviousQueue()
{
    m_queueSnapshotStore->withSnapshots(this, [this](const QJsonObject &root) {
        const QVector<QueueSnapshotChoice> choices = queueSnapshotChoicesFromRoot(root);
        if (choices.isEmpty()) {
            statusBar()->showMessage(QStringLiteral("No saved queues to restore"), 3000);
            return;
        }
        const int index = chooseQueueSnapshot(this,
                                              QStringLiteral("Restore queue"),
                                              QStringLiteral("Restore saved queue:"),
                                              choices);
        if (index < 0) {
            return;
        }
        const QueueSnapshotChoice choice = choices.at(index);
        const QJsonObject snapshot = choice.snapshot;
        const QVector<Track> tracks = tracksFromSnapshotObject(snapshot);
        if (tracks.isEmpty()) {
            statusBar()->showMessage(QStringLiteral("Saved queue is empty"), 3000);
            return;
        }
        // The queue being displaced returns to the backlog under its existing id, so
        // restore can toggle without manufacturing duplicate queue identities.
        const int restoreIndex = std::clamp(snapshot.value(QStringLiteral("index")).toInt(0),
                                            0, static_cast<int>(tracks.size()) - 1);
        beginQueueReplaceIntent();
        m_queueSnapshotStore->restoreSnapshot(snapshot, choice.key, restoreIndex);
        statusBar()->showMessage(QStringLiteral("Restored \"%1\" (%2 tracks)").arg(choice.name).arg(tracks.size()), 4000);
    });
}

void MainWindow::saveCurrentQueueAs()
{
    if (m_player->queue().isEmpty()) {
        statusBar()->showMessage(QStringLiteral("Queue is empty"), 3000);
        return;
    }
    m_queueSnapshotStore->withSnapshots(this, [this](const QJsonObject &root) {
        if (m_player->queue().isEmpty()) {
            statusBar()->showMessage(QStringLiteral("Queue is empty"), 3000);
            return;
        }
        const QString defaultName = nextSavedQueueName(root);
        bool ok = false;
        const QString name = QInputDialog::getText(this, QStringLiteral("Save queue as"),
                                                   QStringLiteral("Queue-playlist name:"),
                                                   QLineEdit::Normal, defaultName, &ok)
                                 .trimmed();
        if (!ok || name.isEmpty()) {
            return;
        }
        m_queueSnapshotStore->saveCurrentQueueAs(name);
        statusBar()->showMessage(QStringLiteral("Saved queue \"%1\"").arg(name), 4000);
    });
}

void MainWindow::mergeSavedQueueViaPlayNext()
{
    m_queueSnapshotStore->withSnapshots(this, [this](const QJsonObject &root) {
        const QVector<QueueSnapshotChoice> choices = queueSnapshotChoicesFromRoot(root);
        if (choices.isEmpty()) {
            statusBar()->showMessage(QStringLiteral("No saved queues"), 3000);
            return;
        }
        const int index = chooseQueueSnapshot(this,
                                              QStringLiteral("Merge saved queue"),
                                              QStringLiteral("Insert via play-next:"),
                                              choices);
        if (index < 0) {
            return;
        }
        const QueueSnapshotChoice choice = choices.at(index);
        const QVector<Track> tracks = tracksFromSnapshotObject(choice.snapshot);
        if (tracks.isEmpty()) {
            statusBar()->showMessage(QStringLiteral("Saved queue is empty"), 3000);
            return;
        }
        enqueueSavedQueueTracks(tracks, true);
        statusBar()->showMessage(QStringLiteral("Merged \"%1\" (%2 tracks)").arg(choice.name).arg(tracks.size()), 4000);
    });
}

void MainWindow::loadExplorerState()
{
    const QJsonObject root = QJsonDocument::fromJson(m_state->setting(QStringLiteral("libraryExplorer.state")).toUtf8()).object();
    m_librarySource = root.value(QStringLiteral("source")).toString() == QStringLiteral("mpd") ? LibrarySource::Mpd : LibrarySource::Local;
    m_localArtist = root.value(QStringLiteral("localArtist")).toString(root.value(QStringLiteral("artist")).toString());
    m_localAlbumTitle = root.value(QStringLiteral("localAlbum")).toString(root.value(QStringLiteral("album")).toString());
    m_coreArtist = root.value(QStringLiteral("coreArtist")).toString();
    m_coreAlbums = root.value(QStringLiteral("coreAlbums")).toString();
    m_mpdArtist = root.value(QStringLiteral("mpdArtist")).toString();
    m_mpdAlbumTitle = root.value(QStringLiteral("mpdAlbum")).toString();
    restoreCurrentSourceSelection();
}

void MainWindow::saveExplorerState()
{
    rememberCurrentSourceSelection();
    QJsonObject root;
    root.insert(QStringLiteral("source"), m_librarySource == LibrarySource::Mpd ? QStringLiteral("mpd") : QStringLiteral("local"));
    root.insert(QStringLiteral("localArtist"), m_localArtist);
    root.insert(QStringLiteral("localAlbum"), m_localAlbumTitle);
    if (m_libraryReader->readsLocalCatalogue()) {
        root.insert(QStringLiteral("coreArtist"), m_coreArtist);
        root.insert(QStringLiteral("coreAlbums"), m_coreAlbums);
    }
    root.insert(QStringLiteral("mpdArtist"), m_mpdArtist);
    root.insert(QStringLiteral("mpdAlbum"), m_mpdAlbumTitle);
    m_state->setSetting(QStringLiteral("libraryExplorer.state"), QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact)));
}

void MainWindow::applySharedTableSettings()
{
    const QJsonObject sharedSettings = QJsonDocument::fromJson(m_state->setting(QStringLiteral("tables.view")).toUtf8()).object();
    const QJsonObject trackSettings = QJsonDocument::fromJson(m_state->setting(QStringLiteral("trackTable.view")).toUtf8()).object();
    const QJsonObject sidebarSettings = QJsonDocument::fromJson(m_state->setting(QStringLiteral("rightSidebar.view")).toUtf8()).object();
    const QJsonObject playlistSettings = QJsonDocument::fromJson(m_state->setting(QStringLiteral("playlistView.view")).toUtf8()).object();
    const int headerHeight = sharedSettings.value(QStringLiteral("headerHeight")).toInt(trackSettings.value(QStringLiteral("headerHeight")).toInt(sidebarSettings.value(QStringLiteral("headerHeight")).toInt(playlistSettings.value(QStringLiteral("headerHeight")).toInt(20))));
    m_trackTable->setHeaderHeight(headerHeight);
    if (m_musicExplorerView != nullptr) {
        QScopedValueRollback<bool> applying(m_applyingTrackTableViewSettings, true);
        m_musicExplorerView->applyTrackTableViewSettingsJson(m_state->setting(QStringLiteral("trackTable.view")));
    }
    m_rightSidebar->setHeaderHeight(headerHeight);
    if (m_playlistView != nullptr) {
        m_playlistView->setHeaderHeight(headerHeight);
    }

    QJsonObject shared;
    shared.insert(QStringLiteral("headerHeight"), headerHeight);
    m_state->setSetting(QStringLiteral("tables.view"), QString::fromUtf8(QJsonDocument(shared).toJson(QJsonDocument::Compact)));
}

void MainWindow::applyTrackInfoPaneVisible(bool visible)
{
    m_playerBar->setTrackInfoPaneVisible(visible);
    m_rightSidebar->setTrackInfoVisible(visible);
    saveRightSidebarViewSettings();
}

void MainWindow::applyCompactMenu(bool compact)
{
    m_playerBar->setCompactMenu(compact);
    if (!m_state) {
        m_requestedCompactMenu = compact;
        return;
    }
    QJsonObject root;
    root.insert(QStringLiteral("compactMenu"), compact);
    m_state->setSetting(QStringLiteral("playerBar.view"), QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact)));
}

void MainWindow::rememberCurrentSourceSelection()
{
    if (m_librarySource == LibrarySource::Mpd) {
        m_mpdArtist = m_currentArtist;
        m_mpdAlbumTitle = albumFilterKey(m_selectedAlbumTitles);
    } else if (browsingLocalCatalogue()) {
        if (!m_currentArtist.isEmpty()) {
            m_coreArtist = m_currentArtist;
            m_coreAlbums = albumFilterKey(m_selectedAlbumTitles);
        }
    } else {
        m_localArtist = m_currentArtist;
        m_localAlbumTitle = albumFilterKey(m_selectedAlbumTitles);
    }
}

void MainWindow::restoreCurrentSourceSelection()
{
    if (m_librarySource == LibrarySource::Mpd) {
        m_currentArtist = m_mpdArtist;
        m_selectedAlbumTitles = normalizedAlbumTitles(m_mpdAlbumTitle.split(QChar(kAlbumFilterSeparator)));
    } else if (browsingLocalCatalogue()) {
        m_currentArtist = m_coreArtist;
        m_selectedAlbumTitles = normalizedAlbumTitles(m_coreAlbums.split(QChar(kAlbumFilterSeparator)));
    } else {
        m_currentArtist = m_localArtist;
        m_selectedAlbumTitles = normalizedAlbumTitles(m_localAlbumTitle.split(QChar(kAlbumFilterSeparator)));
    }
    m_selectedAlbumTitle = m_selectedAlbumTitles.size() == 1 ? m_selectedAlbumTitles.first() : QString();
}

void MainWindow::loadPlaybackProfile()
{
    m_playbackProfile = m_core->activePlaybackProfile();
    m_playerBar->setVolumeControlEnabled(m_playbackProfile.softwareVolume);
}


void MainWindow::savePlaybackProfile() { m_playback->setProfile(m_playbackProfile); }


void MainWindow::loadPlaybackResumeSettings()
{
    const QJsonObject root = QJsonDocument::fromJson(m_librarySettings->setting(QStringLiteral("playback.resumeSettings")).toUtf8()).object();
    m_savePlaybackPositionEnabled = root.value(QStringLiteral("savePosition")).toBool(true);
    m_restorePlaybackStateEnabled = root.value(QStringLiteral("restorePlaybackState")).toBool(true);
}

void MainWindow::savePlaybackResumeSettings()
{
    QJsonObject root;
    root.insert(QStringLiteral("savePosition"), m_savePlaybackPositionEnabled);
    root.insert(QStringLiteral("restorePlaybackState"), m_restorePlaybackStateEnabled);
    m_librarySettings->setSetting(QStringLiteral("playback.resumeSettings"), QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact)));
    const bool save = m_savePlaybackPositionEnabled, restore = m_restorePlaybackStateEnabled;
    m_core->post([save, restore](AppCore &core) { core.playbackStateKeeper()->setResumeSettings(save, restore); });
}

void MainWindow::schedulePlaybackStateSave(bool immediate)
{
    m_core->post([immediate](AppCore &core) { core.playbackStateKeeper()->schedule(immediate); });
}


void MainWindow::savePlaybackState(bool force)
{
    m_core->post([force](AppCore &core) { core.playbackStateKeeper()->save(force); });
}

void MainWindow::configurePlaybackProfile()
{
    PlaybackProfileDialog dialog(this);
    dialog.setCoreClient(m_core);
    dialog.setProfile(m_playbackProfile);
    dialog.requestSharedEndpoints(m_playbackProfile.sharedSink.isEmpty() ? QStringLiteral("auto") : m_playbackProfile.sharedSink);
    dialog.setOutputStatus(m_playback->outputStatus());
    connect(m_playback, &BackendClient::outputStatusChanged, &dialog, [this, &dialog] { dialog.setOutputStatus(m_playback->outputStatus()); });
    if (dialog.exec() == QDialog::Accepted)
        applyProfileTransition(m_playbackProfile, dialog.profile(), dialog.releasedDeviceHw(), dialog.releasedSinkNodeId());
}


void MainWindow::updateOutputIndicator()
{
    const OutputStatus status = m_playback->outputStatus();
    const QString preferred = status.preferredLabel.isEmpty() ? status.preferredEndpoint : status.preferredLabel;
    QString text;
    QString tip;
    switch (status.route) {
    case OutputStatus::Route::Waiting:
        text = QStringLiteral("Waiting for %1").arg(preferred);
        tip = QStringLiteral("Playback resumes when this output returns. Choose another in "
                             "Playback > Output profile.");
        break;
    case OutputStatus::Route::Fallback:
        text = QStringLiteral("%1 missing: system output").arg(preferred);
        tip = QStringLiteral("Playing through the system-managed output until %1 returns.").arg(preferred);
        break;
    case OutputStatus::Route::Unsupported:
        text = QStringLiteral("Output choice unsupported");
        tip = QStringLiteral("%1 cannot route to %2; the system chooses the output.")
                  .arg(status.transport, preferred);
        break;
    default:
        break;
    }
    m_outputIndicator->setText(text);
    m_outputIndicator->setToolTip(tip);
    m_outputIndicator->setVisible(!text.isEmpty());
}

void MainWindow::applyProfileTransition(const PlaybackProfile &, const PlaybackProfile &next,
                                        const QString &releasedHw, int sink)
{
    m_core->post([next, releasedHw, sink](AppCore &core) { core.playbackStateKeeper()->invalidateResume(); core.outputController()->applyProfile(next, releasedHw, sink); });
}

void MainWindow::attemptDeviceTakeover()
{
    m_core->post([](AppCore &core) { core.outputController()->attemptDeviceTakeover(); });
}


void MainWindow::showDsdTakeoverPrompt(const Track &, const QString &)
{
    const auto &snapshot = m_core->snapshot();
    m_takeoverRequestId = snapshot.takeoverRequestId;
    m_pendingDsdTakeoverName = snapshot.takeoverDeviceLabel;
    m_dsdTakeoverSecondsRemaining = snapshot.takeoverSecondsRemaining;
    m_dsdTakeoverPromptActive = m_takeoverRequestId != 0;
    updateDsdTakeoverPromptText();
}


void MainWindow::updateDsdTakeoverPromptText()
{
    m_takeOverDeviceButton->setText(m_dsdTakeoverPromptActive
        ? QStringLiteral("Take over %1 (%2s)").arg(m_pendingDsdTakeoverName).arg(m_dsdTakeoverSecondsRemaining)
        : QStringLiteral("Take over device"));
}


void MainWindow::resolveDsdTakeoverPrompt(bool accepted)
{
    const quint64 id = m_takeoverRequestId;
    m_core->post([id, accepted](AppCore &core) { core.outputController()->resolveDsdTakeover(id, accepted); });
}

bool MainWindow::canReleaseOutputDevice() const { return m_core->snapshot().canReleaseOutputDevice; }


void MainWindow::releaseHeldOutputDevice()
{
    CoreCommand command; command.kind = CoreCommand::Kind::ReleaseOutputDevice; m_core->post(command);
}

void MainWindow::configurePlaybackResume()
{
    PlaybackResumeDialog dialog(this);
    dialog.setSavePositionEnabled(m_savePlaybackPositionEnabled);
    dialog.setRestorePlaybackStateEnabled(m_restorePlaybackStateEnabled);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    m_savePlaybackPositionEnabled = dialog.savePositionEnabled();
    m_restorePlaybackStateEnabled = dialog.restorePlaybackStateEnabled();
    savePlaybackResumeSettings();
    savePlaybackState(true);
    statusBar()->showMessage(QStringLiteral("Playback resume settings updated"), 3000);
}

void MainWindow::loadSearchRankingConfig()
{
    const QString json = m_librarySettings->setting(QStringLiteral("search.ranking"));
    if (m_searchView != nullptr) {
        m_searchView->setRankConfig(Search::RankConfig::fromJsonString(json));
    }
}

void MainWindow::configureSearchRanking()
{
    const QString json = m_librarySettings->setting(QStringLiteral("search.ranking"));
    const Search::RankConfig current = Search::RankConfig::fromJsonString(json);

    RankingDialog dialog(this);
    dialog.setConfig(current);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    const Search::RankConfig updated = dialog.config();
    m_librarySettings->setSetting(QStringLiteral("search.ranking"), updated.toJsonString());
    if (m_searchView != nullptr) {
        m_searchView->setRankConfig(updated);
    }
    statusBar()->showMessage(QStringLiteral("Search ranking updated"), 3000);
}

void MainWindow::configureLinkRoots()
{
    readLibrary([](LibraryReader::Stores &stores) { return stores.library.linkRoots(); }, [this](QVector<LinkRoot> existing) {
        LinkRootsDialog dialog(this); dialog.setLinkRoots(existing);
        if (dialog.exec() != QDialog::Accepted) return;
        const auto updated = dialog.linkRoots();
        writeLibrary(LibraryWriter::Store::Library, [existing, updated](LibraryWriter::Stores &stores, QString &error) {
            for (const auto &root : existing) if (!stores.library.removeLinkRoot(root.id)) { error = stores.library.lastError(); return false; }
            for (auto root : updated) { root.id = 0; if (!stores.library.saveLinkRoot(root)) { error = stores.library.lastError(); return false; } }
            return true;
        }, [this] { statusBar()->showMessage(QStringLiteral("Link roots updated"), 3000); });
    });
}


void MainWindow::configureSourceDirectories()
{
    readLibrary([](LibraryReader::Stores &stores) { return stores.library.scanRoots(); }, [this](QVector<ScanRoot> existing) {
        SourceDirectoriesDialog dialog(this); dialog.setScanRoots(existing);
        connect(&dialog, &SourceDirectoriesDialog::scanRootsRequested, this, &MainWindow::scanSourceRoots);
        if (dialog.exec() != QDialog::Accepted) return;
        const auto updated = dialog.scanRoots();
        m_librarySourcesChanging = m_libraryReader->readsLocalCatalogue();
        if (m_librarySourcesChanging) {
            cancelLibraryFilePlayback();
            if (browsingLocalCatalogue()) {
                ++m_catalogueEpoch;
                m_visibleAlbums.clear();
                m_albumGrid->setAlbums({});
                m_trackTable->setTracks({});
                if (m_musicExplorerView) m_musicExplorerView->setAlbums({});
            }
            m_libraryReader->supersede(m_directoryRequests, ++m_readRevisions[m_directoryRequests]);
            if (m_libraryFileExplorer) m_libraryFileExplorer->setLibraryEntries({}, {});
        }
        m_core->updateLibraryRoots(*m_libraryWriter, existing, updated, m_librarySourcesChanging, this,
            [this](Async::Result<bool> result) {
                const bool ok = result.ok() && *result.value;
                const bool refresh = std::exchange(m_librarySourcesChanging, false);
                if (refresh && m_searchView) m_searchView->invalidateIndex(databasePath());
                if (refresh && m_playlistView) m_playlistView->reloadPlaylists();
                if (!ok) {
                    if (refresh) {
                        refreshArtists();
                        refreshLibraryFileExplorer();
                    }
                    if (result.status == Async::Status::Failed) showStorageError(result.error.message);
                    return;
                }
                refreshArtists();
                refreshLibraryFileExplorer();
                statusBar()->showMessage(QStringLiteral("Source directories updated"), 3000);
            });
    });
}


void MainWindow::findTrackFile(const Track &track)
{
    if (track.hasServiceSource()) {
        statusBar()->showMessage(QStringLiteral("This track belongs to an extension and has no local library file"), 5000);
        return;
    }

    if (track.path.isEmpty()) return;
    const auto open = [this](PathResolution resolution) {
        if (resolution.preferredPath.isEmpty()) {
            QMessageBox::warning(this,
                                 QStringLiteral("Open containing directory"),
                                 QStringLiteral("%1\n\nCandidates:\n%2")
                                     .arg(resolution.failureReason, resolution.candidates.join(QLatin1Char('\n'))));
            return;
        }
        // Try the FreeDesktop ShowItems D-Bus API first; it pre-selects the file
        // in the running file manager (Nautilus, Dolphin, Nemo, Thunar 3+, etc.).
        // Fall back to opening the parent directory via QDesktopServices when no
        // file manager is registered on the session bus.
        const QString fileUrl = QUrl::fromLocalFile(resolution.preferredPath).toString();
        const auto session = QDBusConnection::sessionBus();
        const auto *iface = session.interface();
        if (iface && iface->isServiceRegistered(QStringLiteral("org.freedesktop.FileManager1"))) {
            auto msg = QDBusMessage::createMethodCall(QStringLiteral("org.freedesktop.FileManager1"),
                                                      QStringLiteral("/org/freedesktop/FileManager1"),
                                                      QStringLiteral("org.freedesktop.FileManager1"),
                                                      QStringLiteral("ShowItems"));
            msg << QStringList{fileUrl} << QString{};
            session.asyncCall(msg);
        } else {
            QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(resolution.preferredPath).absolutePath()));
        }
        statusBar()->showMessage(QStringLiteral("Resolved %1").arg(resolution.preferredPath), 5000);
    };
    if (track.localFile) {
        withCurrentLocalFile(track, [open](Track file, auto) {
            PathResolution resolution;
            resolution.preferredPath = file.path;
            open(std::move(resolution));
        });
    } else {
        readLibrary([track](LibraryReader::Stores &stores) {
            return PathResolver(stores.library.linkRoots()).resolveLocalPath(track.path, PathUse::Read);
        }, open);
    }
}

void MainWindow::withCurrentLocalFile(const Track &track, std::function<void(Track, MetadataBlob::FullMetadata)> use)
{
    auto read = [this, use = std::move(use)](const Track &selected) mutable {
        auto *context = new QObject(this);
        m_libraryReader->localFileDetails(context, selected,
            [this, context, identity = selected.localCatalogue, use = std::move(use)](auto result) {
                context->deleteLater();
                if (result.status == Async::Status::Failed) showStorageError(result.error.message);
                if (!result.ok()) return;
                if (!*result.value) {
                    statusBar()->showMessage(QStringLiteral("This library file is no longer available"), 5000);
                    return;
                }
                auto &[file, metadata] = **result.value;
                file.localCatalogue = identity;
                use(std::move(file), std::move(metadata));
            });
    };
    if (track.localCatalogue) {
        validateCatalogueTracks({track}, [read = std::move(read)](const QVector<Track> &current) mutable {
            if (!current.isEmpty()) read(current.first());
        });
    } else {
        read(track);
    }
}

void MainWindow::showTrackProperties(const Track &track)
{
    if (track.path.isEmpty()) return;
    const auto &snapshot = m_core->snapshot();
    if (snapshot.unverifiedRendition && track.queueOccurrenceId == snapshot.currentTrack.queueOccurrenceId) {
        Track displayed = snapshot.currentTrack;
        snapshot.unverifiedRendition->setDisplayProperties(displayed);
        auto *dialog = new TrackPropertiesDialog(displayed, {}, this, /*qualityUnverified=*/true);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->show();
        return;
    }
    if (track.localFile) {
        withCurrentLocalFile(track, [this](Track file, MetadataBlob::FullMetadata tags) {
            auto *dialog = new TrackPropertiesDialog(file, tags, this);
            dialog->setAttribute(Qt::WA_DeleteOnClose);
            dialog->show();
        });
        return;
    }
    readLibrary([track](LibraryReader::Stores &stores) {
        auto full = stores.library.trackForPath(track.path);
        if (full.path.isEmpty()) full = track;
        return std::make_pair(full, stores.library.fullMetadata(track.path));
    }, [this](auto values) {
        auto *dialog = new TrackPropertiesDialog(values.first, values.second, this);
        dialog->setAttribute(Qt::WA_DeleteOnClose); dialog->show();
    });
}


void MainWindow::configureTrackInfoPanel()
{
    m_rightSidebar->configureTrackInfoPanel(this);
}

int MainWindow::nowPlayingArtSize() const
{
    return std::clamp(m_state->setting(QStringLiteral("artwork.size"), QStringLiteral("1024")).toInt(),
                      ArtworkSizing::kMinCoverSize, ArtworkSizing::kMaxCoverSize);
}

void MainWindow::configureAlbumArtResolution()
{
    const int current = nowPlayingArtSize();
    bool ok = false;
    const int size = QInputDialog::getInt(this,
                                          QStringLiteral("Album art resolution"),
                                          QStringLiteral("Local now-playing cover size (pixels, square).\nHigher is sharper but uses more cache space."),
                                          current, ArtworkSizing::kMinCoverSize, ArtworkSizing::kMaxCoverSize, 64, &ok);
    if (!ok || size == current) {
        return;
    }

    m_state->setSetting(QStringLiteral("artwork.size"), QString::number(size));
    // The grid, Music Explorer and service covers use their own renditions.
    updateCurrentAlbumArt();
    scheduleArtworkBudgetUpdate();
}

void MainWindow::configureArtworkCache()
{
    const qint64 saved = std::max<qint64>(0, m_state->setting(QStringLiteral("artwork.cacheBudgetBytes")).toLongLong());
    ArtworkCacheDialog dialog(m_artworkUsage, saved, this);
    // Live reports keep the figures current while the dialog is open.
    const QMetaObject::Connection updates = connect(m_artworkCache, &ArtworkCache::usageChanged, &dialog,
                                                    &ArtworkCacheDialog::setUsage);
    m_artworkCache->requestUsage();
    const bool accepted = dialog.exec() == QDialog::Accepted;
    disconnect(updates);
    if (!accepted) {
        return;
    }
    if (dialog.followsRecommendation()) {
        m_state->removeSetting(QStringLiteral("artwork.cacheBudgetBytes"));
    } else {
        m_state->setSetting(QStringLiteral("artwork.cacheBudgetBytes"), QString::number(dialog.budgetBytes()));
    }
    pushArtworkBudgetInputs();
}

void MainWindow::noteLibraryAlbumCount(const QVector<Artist> &artists)
{
    qint64 albums = 0;
    for (const Artist &artist : artists) albums += artist.albumCount;
    if (albums == m_libraryAlbumCount) return;
    m_libraryAlbumCount = albums;
    scheduleArtworkBudgetUpdate();
}

void MainWindow::scheduleArtworkBudgetUpdate()
{
    if (m_artworkBudgetTimer != nullptr) m_artworkBudgetTimer->start();
}

void MainWindow::pushArtworkBudgetInputs()
{
    // The recommendation needs the library's size; until it is read, nothing is evicted.
    if (m_artworkCache == nullptr || m_libraryAlbumCount < 0) return;
    m_artworkCache->setBudgetInputs({
        .albumCount = m_libraryAlbumCount,
        .gridSize = m_albumGrid->artworkRequestSize(),
        .nowPlayingSize = nowPlayingArtSize(),
        .userBudgetBytes = std::max<qint64>(0, m_state->setting(QStringLiteral("artwork.cacheBudgetBytes")).toLongLong()),
    });
}

void MainWindow::configurePlaylistMetadataDisplay()
{
    if (m_playlistView == nullptr) {
        return;
    }
    m_playlistView->configureMetadataDisplay(this);
    savePlaylistViewSettings();
}

KeyBindingOverrides MainWindow::savedKeyBindingOverrides(const char *scopeId) const
{
    const KeyBindingScope *scope = keyBindingScope(QString::fromLatin1(scopeId));
    return scope != nullptr ? keyBindingOverridesFromJson(m_state->setting(scope->settingsKey), *scope)
                            : KeyBindingOverrides{};
}

void MainWindow::configureKeybindings()
{
    KeybindingsDialog dialog(this);
    QVector<QPair<QString, QString>> navExtensions;
    for (const auto &ext : m_extensions) {
        if (extensionCanInvokeActions(ext.state)
            && ext.granted.contains(ExtensionCatalogue::capability)
            && !ext.destinations.isEmpty()) {
            navExtensions.append({ext.id, ext.name});
        }
    }
    dialog.setExtensionNavigationTargets(navExtensions);
    for (const KeyBindingScope &scope : editableKeyBindingScopes()) {
        dialog.setOverrides(scope.id, savedKeyBindingOverrides(scope.id.toLatin1().constData()));
    }
    if (m_panelSearch != nullptr) {
        dialog.setMainPanelProfileName(m_panelSearch->keyBindingProfileName());
    }
    dialog.setFileExplorerProfileName(m_libraryFileExplorer != nullptr
                                          ? m_libraryFileExplorer->keyBindingProfileName()
                                          : m_state->setting(QStringLiteral("fileExplorer.keyBindingProfile"),
                                                             defaultKeyBindingProfiles().isEmpty()
                                                                 ? QStringLiteral("vim")
                                                                 : defaultKeyBindingProfiles().first().name));
    dialog.setQueueProfileName(m_queueScreen != nullptr
                                   ? m_queueScreen->keyBindingProfileName()
                                   : m_state->setting(QStringLiteral("queueScreen.keyBindingProfile"),
                                                      defaultQueueKeyBindingProfileName()));
    dialog.setFileExplorerKeyHintsVisible(m_libraryFileExplorer != nullptr
                                              ? m_libraryFileExplorer->isKeyHintBarVisible()
                                              : m_state->setting(QStringLiteral("fileExplorer.showKeyHints")) == QStringLiteral("true"));

    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    for (const KeyBindingScope &scope : editableKeyBindingScopes()) {
        const KeyBindingOverrides overrides = dialog.overrides(scope.id);
        if (overrides.isEmpty()) {
            m_state->removeSetting(scope.settingsKey);
        } else {
            m_state->setSetting(scope.settingsKey, keyBindingOverridesToJson(overrides));
        }
    }
    const KeyBindingOverrides queueOverrides = dialog.overrides(QString::fromLatin1(KeyBindingScopeId::Queue));
    const KeyBindingOverrides libraryOverrides = dialog.overrides(QString::fromLatin1(KeyBindingScopeId::Library));
    const KeyBindingOverrides explorerOverrides = dialog.overrides(QString::fromLatin1(KeyBindingScopeId::Explorer));
    if (m_panelSearch != nullptr) {
        m_panelSearch->setKeyBindingProfileName(dialog.mainPanelProfileName());
        m_panelSearch->setKeyBindingOverrides(libraryOverrides);
        saveMainWindowViewSettings();
    }
    for (FileExplorerView *explorer : {m_libraryFileExplorer, m_freeRoamFileExplorer}) {
        if (explorer != nullptr) {
            explorer->setKeyBindingOverrides(explorerOverrides);
            explorer->setKeyBindingProfileName(dialog.fileExplorerProfileName());
        }
    }
    if (m_queueScreen != nullptr) {
        m_queueScreen->setKeyBindingProfileName(dialog.queueProfileName());
        m_queueScreen->setKeyBindingOverrides(queueOverrides);
    }
    if (m_libraryFileExplorer != nullptr) {
        m_libraryFileExplorer->setKeyHintBarVisible(dialog.fileExplorerKeyHintsVisible());
    }
    if (m_freeRoamFileExplorer != nullptr) {
        m_freeRoamFileExplorer->setKeyHintBarVisible(dialog.fileExplorerKeyHintsVisible());
    }
    m_state->setSetting(QStringLiteral("fileExplorer.keyBindingProfile"), dialog.fileExplorerProfileName());
    m_state->setSetting(QStringLiteral("queueScreen.keyBindingProfile"), dialog.queueProfileName());
    m_state->setSetting(QStringLiteral("fileExplorer.showKeyHints"),
                        dialog.fileExplorerKeyHintsVisible() ? QStringLiteral("true") : QStringLiteral("false"));
    rebuildNavigationShortcuts();
}

void MainWindow::jumpToTrackInfoArtist(const QString &artistName)
{
    if (m_player) {
        const Track current = m_player->currentTrack();
        if (current.hasServiceSource() && !current.extensionArtistKey.isEmpty()) {
            openExtensionTrackDetail(current, ExtensionCatalogue::SubjectKind::Artist, artistName);
            return;
        }
    }
    if (browsingLocalCatalogue()) {
        const auto &track = m_player->currentTrack();
        if (!track.localCatalogue) return;
        if (m_artistSidebar->selectArtist(track.localCatalogue->artistKey)) {
            selectArtist(track.localCatalogue->artistKey);
        } else if (m_artistSidebar->groupMode() != BrowseGroupMode::AlbumArtist) {
            m_artistSidebar->setGroupMode(BrowseGroupMode::AlbumArtist);
            m_coreArtist = track.localCatalogue->artistKey;
            m_coreAlbums.clear();
        }
        return;
    }
    if (artistName.isEmpty()) {
        return;
    }
    if (m_artistSidebar->selectArtist(artistName)) {
        selectArtist(artistName);
    }
}

void MainWindow::jumpToTrackInfoAlbum(const QString &artistName, const QString &albumTitle)
{
    if (m_player) {
        const Track current = m_player->currentTrack();
        if (current.hasServiceSource() && !current.extensionAlbumKey.isEmpty()) {
            openExtensionTrackDetail(current, ExtensionCatalogue::SubjectKind::Release, albumTitle);
            return;
        }
    }
    if (browsingLocalCatalogue()) {
        revealTrackInLibrary(m_player->currentTrack());
        return;
    }
    if (artistName.isEmpty()) {
        return;
    }
    jumpToTrackInfoArtist(artistName);
    if (!albumTitle.isEmpty() && m_selectedAlbumTitle != albumTitle) {
        selectAlbumFilter(albumTitle);
    }
}

void MainWindow::showGenreCuration() { GenreCurationDialog dialog(m_libraryReader, m_libraryWriter, m_core, this); dialog.exec(); }


void MainWindow::showRadioCustomization()
{
    RadioCustomizationDialog dialog(m_core, this);
    dialog.exec();
}

void MainWindow::showAnalysisStatus()
{
    AudioAnalysisStatusDialog dialog(m_core->environment().featuresPath,
                                     [this]() { return audioAnalysisLiveStatus(); },
                                     resolveMuzaitenIndexBinary(),
                                     this);
    dialog.exec();
}

void MainWindow::configureSemanticProvider()
{
    startSemanticStatusRequest(false);
}

void MainWindow::downloadSemanticModel()
{
    startSemanticStatusRequest(true);
}

bool MainWindow::semanticStatusRequestCurrent(quint64 generation) const
{
    return generation == m_semanticStatusGeneration
        && m_semanticStatusPathTimer != nullptr && m_semanticStatusPathTimer->isActive()
        && m_semanticStatusBinary == resolveMuzaitenIndexBinary()
        && m_semanticStatusDataDir == AppPaths::requestedDataDir()
        && m_semanticStatusProviderPath == m_state->setting(QStringLiteral("analysis.semantic.providerPath"));
}

void MainWindow::cancelSemanticStatusRequest()
{
    const quint64 canceledGeneration = m_semanticStatusGeneration;
    const bool active = m_semanticStatusPathTimer != nullptr && m_semanticStatusPathTimer->isActive();
    m_semanticStatusGeneration = ++nextSemanticStatusGeneration;
    if (m_semanticStatusPathTimer) m_semanticStatusPathTimer->stop();
    if (auto *dialog = m_semanticStatusDialog.data()) {
        m_semanticStatusDialog = nullptr;
        dialog->reject();
        dialog->deleteLater();
    }
    if (active && canceledGeneration != 0) {
        m_core->post([canceledGeneration](AppCore &core) {
            core.analysisService()->cancelSemanticStatus(canceledGeneration);
        });
    }
}

void MainWindow::startSemanticStatusRequest(bool forDownload)
{
    cancelSemanticStatusRequest();
    if (forDownload && m_core->snapshot().semanticModelRunning) {
        statusBar()->showMessage(QStringLiteral("Semantic model download is already running"), 5000);
        return;
    }
    const quint64 generation = m_semanticStatusGeneration;
    m_semanticStatusBinary = resolveMuzaitenIndexBinary();
    m_semanticStatusDataDir = AppPaths::requestedDataDir();
    m_semanticStatusProviderPath = m_state->setting(QStringLiteral("analysis.semantic.providerPath"));
    m_semanticStatusForDownload = forDownload;
    if (!m_semanticStatusPathTimer) {
        m_semanticStatusPathTimer = new QTimer(this);
        m_semanticStatusPathTimer->setObjectName(QStringLiteral("semantic.status.path-watch"));
        m_semanticStatusPathTimer->setInterval(100);
        connect(m_semanticStatusPathTimer, &QTimer::timeout, this, [this] {
            if (!semanticStatusRequestCurrent(m_semanticStatusGeneration)) {
                cancelSemanticStatusRequest();
                statusBar()->showMessage(QStringLiteral("Semantic provider status canceled because its path changed"), 8000);
            }
        });
    }
    m_semanticStatusPathTimer->start();
    if (m_semanticStatusBinary.isEmpty()) {
        finishSemanticStatusRequest(generation, forDownload, {}, QStringLiteral("muzaiten was not found"));
        return;
    }
    auto *waiting = new QDialog(this);
    waiting->setObjectName(QStringLiteral("semantic.status.waiting"));
    waiting->setAttribute(Qt::WA_DeleteOnClose);
    waiting->setWindowTitle(forDownload ? QStringLiteral("Download semantic model") : QStringLiteral("Semantic provider setup"));
    auto *layout = new QVBoxLayout(waiting);
    layout->addWidget(new QLabel(QStringLiteral("Checking semantic provider status…"), waiting));
    auto *progress = new QProgressBar(waiting);
    progress->setRange(0, 0);
    layout->addWidget(progress);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, waiting);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, waiting, &QDialog::reject);
    connect(waiting, &QDialog::rejected, this, [this, waiting, generation] {
        if (generation != m_semanticStatusGeneration) return;
        if (m_semanticStatusDialog == waiting) m_semanticStatusDialog = nullptr;
        cancelSemanticStatusRequest();
        statusBar()->showMessage(QStringLiteral("Semantic provider status check canceled"), 5000);
    });
    m_semanticStatusDialog = waiting;
    waiting->show();
    const QString binary = m_semanticStatusBinary;
    m_core->post([binary, generation](AppCore &core) {
        core.analysisService()->requestSemanticStatus(binary, generation);
    });
}


void MainWindow::finishSemanticStatusRequest(quint64 generation, bool forDownload,
                                            const QJsonObject &semantic, const QString &error)
{
    if (!semanticStatusRequestCurrent(generation)) {
        if (generation == m_semanticStatusGeneration) {
            cancelSemanticStatusRequest();
        }
        return;
    }
    m_core->post([generation](AppCore &core) {
        core.analysisService()->cancelSemanticStatus(generation);
    });
    if (auto *waiting = m_semanticStatusDialog.data()) {
        m_semanticStatusDialog = nullptr;
        waiting->hide();
        waiting->deleteLater();
    }
    if (forDownload) {
        if (!error.isEmpty()) {
            cancelSemanticStatusRequest();
            statusBar()->showMessage(error + QStringLiteral("; open Semantic provider setup"), 8000);
            return;
        }
        showSemanticModelConsent(generation, semantic);
    } else {
        showSemanticProviderSetup(generation, semantic, error);
    }
}

void MainWindow::showSemanticProviderSetup(quint64 generation, const QJsonObject &status,
                                          const QString &error)
{
    const QString saved = m_semanticStatusProviderPath;
    auto *box = new QMessageBox(this);
    box->setObjectName(QStringLiteral("semantic.provider.setup"));
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setWindowTitle(QStringLiteral("Semantic provider setup"));
    box->setIcon(QMessageBox::Information);
    box->setText(status.value(QStringLiteral("state")).toString(QStringLiteral("Provider status unavailable")));
    QString information = QStringLiteral("Configured path: %1\nResolved path: %2\nDiscovery source: %3")
                              .arg(saved.isEmpty() ? QStringLiteral("Automatic") : saved,
                                   status.value(QStringLiteral("provider_path")).toString(QStringLiteral("none")),
                                   status.value(QStringLiteral("provider_source")).toString(QStringLiteral("none")));
    if (!error.isEmpty()) {
        information += QLatin1Char('\n') + error;
    }
    box->setInformativeText(information);
    box->setDetailedText(QStringLiteral(
        "Install command:\nuv tool install 'muzaiten-features-clap[model]'\n\n"
        "The application never runs uv. This command is copyable and must be run by you."));
    QPushButton *automatic = box->addButton(QStringLiteral("Use automatic discovery"), QMessageBox::ActionRole);
    QPushButton *choose = box->addButton(QStringLiteral("Choose executable…"), QMessageBox::ActionRole);
    box->addButton(QMessageBox::Close);
    connect(box, &QDialog::finished, this, [this, box, automatic, choose, saved, generation]() {
        if (m_semanticStatusDialog == box) m_semanticStatusDialog = nullptr;
        if (!semanticStatusRequestCurrent(generation)) {
            if (generation == m_semanticStatusGeneration) cancelSemanticStatusRequest();
            return;
        }
        if (box->clickedButton() == automatic) {
            m_state->removeSetting(QStringLiteral("analysis.semantic.providerPath"));
            cancelSemanticStatusRequest();
        } else if (box->clickedButton() == choose) {
            auto *picker = new QFileDialog(this, QStringLiteral("Choose muzaiten-features-clap"),
                                           saved.isEmpty() ? QDir::homePath() : saved);
            picker->setAttribute(Qt::WA_DeleteOnClose);
            picker->setFileMode(QFileDialog::ExistingFile);
            connect(picker, &QFileDialog::fileSelected, this, [this, picker, generation](const QString &path) {
                if (m_semanticStatusDialog == picker) m_semanticStatusDialog = nullptr;
                if (semanticStatusRequestCurrent(generation) && !path.isEmpty()) {
                    m_state->setSetting(QStringLiteral("analysis.semantic.providerPath"), path);
                }
                if (generation == m_semanticStatusGeneration) cancelSemanticStatusRequest();
            });
            connect(picker, &QDialog::rejected, this, [this, picker, generation]() {
                if (m_semanticStatusDialog == picker) m_semanticStatusDialog = nullptr;
                if (generation == m_semanticStatusGeneration) cancelSemanticStatusRequest();
            });
            m_semanticStatusDialog = picker;
            picker->open();
        } else {
            cancelSemanticStatusRequest();
        }
    });
    m_semanticStatusDialog = box;
    box->open();
}

void MainWindow::showSemanticModelConsent(quint64 generation, const QJsonObject &semantic)
{
    const QJsonObject model = semantic.value(QStringLiteral("provider")).toObject()
                                  .value(QStringLiteral("model")).toObject();
    if (model.isEmpty()) {
        cancelSemanticStatusRequest();
        statusBar()->showMessage(QStringLiteral("Semantic provider is not ready; open Semantic provider setup"), 8000);
        return;
    }
    const double downloadMb = model.value(QStringLiteral("approximate_bytes")).toDouble() / 1'000'000.0;
    const double convertedMb =
        model.value(QStringLiteral("converted_approximate_bytes")).toDouble() / 1'000'000.0;
    const double audioOnlyMb =
        model.value(QStringLiteral("audio_component_approximate_bytes")).toDouble() / 1'000'000.0;
    QString sizeLines = QStringLiteral("Download size: about %1 MB").arg(downloadMb, 0, 'f', 0);
    // With a hosted bundle the download already is the converted model, so a
    // second line would double-count the same bytes.
    if (convertedMb > 0.0 && qAbs(convertedMb - downloadMb) > 1.0) {
        sizeLines += QStringLiteral("\nConversion adds about %1 MB of ONNX artifacts")
                         .arg(convertedMb, 0, 'f', 0);
    }
    // Older providers do not report the audio-only size; without it there is
    // no partial download to offer, so the dialog stays a plain yes/no.
    const bool offerAudioOnly = audioOnlyMb > 0.0;
    if (offerAudioOnly) {
        sizeLines += QStringLiteral(
            "\nAudio only: about %1 MB (radio and analysis; no free-text search)")
                         .arg(audioOnlyMb, 0, 'f', 0);
    }
    const QString consent = QStringLiteral(
        "Source: %1\nLicense: %2\n%3\nCache: %4\nSHA-256: %5\n\nDownload and verify this model?")
                                .arg(model.value(QStringLiteral("source")).toString(),
                                     model.value(QStringLiteral("license")).toString(),
                                     sizeLines,
                                     model.value(QStringLiteral("cache_path")).toString(),
                                     model.value(QStringLiteral("sha256")).toString());
    auto *box = new QMessageBox(QMessageBox::Question, QStringLiteral("Download semantic model"),
                                consent, QMessageBox::NoButton, this);
    box->setObjectName(QStringLiteral("semantic.model.consent"));
    box->setAttribute(Qt::WA_DeleteOnClose);
    QAbstractButton *fullButton = nullptr;
    QPushButton *audioButton = nullptr;
    if (offerAudioOnly) {
        auto *full = box->addButton(QStringLiteral("Full model"), QMessageBox::AcceptRole);
        fullButton = full;
        audioButton = box->addButton(QStringLiteral("Audio only"), QMessageBox::AcceptRole);
        box->addButton(QMessageBox::Cancel);
        box->setDefaultButton(full);
    } else {
        box->setStandardButtons(QMessageBox::Yes | QMessageBox::No);
        fullButton = box->button(QMessageBox::Yes);
    }
    connect(box, &QDialog::finished, this, [this, box, fullButton, audioButton, generation]() {
        if (m_semanticStatusDialog == box) m_semanticStatusDialog = nullptr;
        if (!semanticStatusRequestCurrent(generation)) {
            if (generation == m_semanticStatusGeneration) cancelSemanticStatusRequest();
            return;
        }
        const bool accepted = box->clickedButton() == fullButton
            || (audioButton != nullptr && box->clickedButton() == audioButton);
        const QString components = audioButton != nullptr && box->clickedButton() == audioButton
            ? QStringLiteral("audio") : QStringLiteral("full");
        const QString binary = m_semanticStatusBinary;
        cancelSemanticStatusRequest();
        if (accepted && !m_core->snapshot().semanticModelRunning) {
            startSemanticModelDownload(binary, components);
        }
    });
    m_semanticStatusDialog = box;
    box->open();
}

void MainWindow::startSemanticModelDownload(const QString &binary, const QString &components)
{
    m_core->post([binary, components](AppCore &core) { core.analysisService()->downloadSemanticModel(binary, components); });
}


void MainWindow::showDuplicateCopies()
{
    DuplicateCopiesDialog dialog(m_libraryReader, m_libraryWriter, m_core, m_core->environment().featuresPath, this);
    dialog.exec();
}


void MainWindow::startAudioAnalysis()
{
    const QString binary = resolveMuzaitenIndexBinary();
    const int power = analysisPowerSetting();
    m_core->post([binary, power](AppCore &core) { core.analysisService()->start(binary, power); });
}


void MainWindow::cancelAudioAnalysis() { m_core->post([](AppCore &core) { core.analysisService()->cancel(); }); }

bool MainWindow::handleAudioAnalysisProgressLine(const QString &line)
{
    if (line.isEmpty()) {
        return false;
    }
    QJsonParseError jsonError;
    const QJsonDocument eventDocument = QJsonDocument::fromJson(line.toUtf8(), &jsonError);
    if (jsonError.error == QJsonParseError::NoError && eventDocument.isObject()) {
        const QJsonObject event = eventDocument.object();
        const QString kind = event.value(QStringLiteral("event")).toString();
        const QString phase = event.value(QStringLiteral("phase")).toString();
        if (kind == QLatin1String("progress")) {
            m_audioAnalysisRunState.running = true;
            m_audioAnalysisRunState.analyzed = event.value(QStringLiteral("completed")).toInt();
            m_audioAnalysisRunState.total = event.value(QStringLiteral("total")).toInt();
            m_audioAnalysisRunState.rate = event.contains(QStringLiteral("rate"))
                ? event.value(QStringLiteral("rate")).toDouble()
                : -1.0;
            if (event.contains(QStringLiteral("eta_seconds"))) {
                // Provider events send fractional seconds; toInteger() would
                // return 0 for any non-integral double and freeze the menu at
                // "~0s left" for whole phases.
                m_audioAnalysisRunState.etaSecs = static_cast<qint64>(
                    std::llround(event.value(QStringLiteral("eta_seconds")).toDouble()));
            } else {
                m_audioAnalysisRunState.etaSecs.reset();
            }
            if (phase == QLatin1String("scalar-features")) {
                m_audioAnalysisRunState.phase = AudioAnalysisData::LiveStatus::Phase::WritingFeatures;
            } else if (phase == QLatin1String("semantic-embeddings")) {
                m_audioAnalysisRunState.phase = AudioAnalysisData::LiveStatus::Phase::SemanticEmbeddings;
            } else if (phase == QLatin1String("semantic-neighbors")) {
                m_audioAnalysisRunState.phase = AudioAnalysisData::LiveStatus::Phase::SemanticNeighbors;
            } else if (phase == QLatin1String("model-download")) {
                m_audioAnalysisRunState.phase = AudioAnalysisData::LiveStatus::Phase::ModelDownload;
            } else if (phase == QLatin1String("model-convert")) {
                m_audioAnalysisRunState.phase = AudioAnalysisData::LiveStatus::Phase::ModelConvert;
            } else {
                m_audioAnalysisRunState.phase = AudioAnalysisData::LiveStatus::Phase::AnalyzingFiles;
            }
            m_playerBar->setAudioAnalysisRunStatus(
                true, AudioAnalysisData::progressLabel(m_audioAnalysisRunState));
            return true;
        }
        if (kind == QLatin1String("phase")) {
            m_audioAnalysisRunState.running = true;
            m_audioAnalysisRunState.phase = phase == QLatin1String("grouping")
                ? AudioAnalysisData::LiveStatus::Phase::Grouping
                : AudioAnalysisData::LiveStatus::Phase::WritingFeatures;
            // Counters, rate, and ETA belong to the phase that produced
            // them; carrying them across a phase boundary shows the new
            // phase with the old phase's numbers.
            m_audioAnalysisRunState.analyzed = 0;
            m_audioAnalysisRunState.total = 0;
            m_audioAnalysisRunState.rate = -1.0;
            m_audioAnalysisRunState.etaSecs.reset();
            m_playerBar->setAudioAnalysisRunStatus(
                true, AudioAnalysisData::phaseLabel(m_audioAnalysisRunState.phase) + QStringLiteral("…"));
            return true;
        }
        if (kind == QLatin1String("result")) {
            return false;
        }
    }
    static const QRegularExpression progressPattern(
        QStringLiteral("^progress\\s+(\\d+)/(\\d+)(?:\\s+elapsed=([0-9.]+)\\s+rate=([0-9.]+|-)\\s+eta=(\\d+|-))?$"));
    const QRegularExpressionMatch match = progressPattern.match(line);
    if (match.hasMatch()) {
        m_audioAnalysisRunState.running = true;
        if (m_audioAnalysisRunState.phase == AudioAnalysisData::LiveStatus::Phase::Idle) {
            m_audioAnalysisRunState.phase = AudioAnalysisData::LiveStatus::Phase::AnalyzingFiles;
        }
        m_audioAnalysisRunState.analyzed = match.captured(1).toInt();
        m_audioAnalysisRunState.total = match.captured(2).toInt();
        if (!match.captured(3).isEmpty()) {
            m_audioAnalysisRunState.elapsedSecs = match.captured(3).toDouble();
        }
        if (!match.captured(4).isEmpty()) {
            if (match.captured(4) == QLatin1String("-")) {
                m_audioAnalysisRunState.rate = -1.0;
            } else {
                m_audioAnalysisRunState.rate = match.captured(4).toDouble();
            }
        }
        if (!match.captured(5).isEmpty() && match.captured(5) != QLatin1String("-")) {
            m_audioAnalysisRunState.etaSecs = match.captured(5).toLongLong();
        } else {
            m_audioAnalysisRunState.etaSecs.reset();
        }
        m_playerBar->setAudioAnalysisRunStatus(true, AudioAnalysisData::progressLabel(m_audioAnalysisRunState));
        return true;
    }
    if (line == QLatin1String("phase grouping")
        || line == QLatin1String("phase features")) {
        m_audioAnalysisRunState.running = true;
        m_audioAnalysisRunState.analyzed = 0;
        m_audioAnalysisRunState.total = 0;
        m_audioAnalysisRunState.rate = -1.0;
        m_audioAnalysisRunState.etaSecs.reset();
        if (line == QLatin1String("phase grouping")) {
            m_audioAnalysisRunState.phase = AudioAnalysisData::LiveStatus::Phase::Grouping;
            m_playerBar->setAudioAnalysisRunStatus(true, QStringLiteral("Grouping tracks..."));
        } else {
            m_audioAnalysisRunState.phase = AudioAnalysisData::LiveStatus::Phase::WritingFeatures;
            m_playerBar->setAudioAnalysisRunStatus(true, QStringLiteral("Writing features..."));
        }
        return true;
    }
    return false;
}

AudioAnalysisData::LiveStatus MainWindow::audioAnalysisLiveStatus() const
{
    return m_audioAnalysisRunState;
}

QString MainWindow::resolveMuzaitenIndexBinary() const
{
    return AppCore::featuresBinary();
}

void MainWindow::configureMpdSource()
{
    QString startPath = m_librarySettings->setting(QStringLiteral("mpd.configPath"));
    if (startPath.isEmpty()) {
        for (const QString &candidate : MpdConfigParser::defaultConfigCandidates()) {
            if (QFileInfo::exists(candidate)) {
                startPath = candidate;
                break;
            }
        }
    }

    const QString path = QFileDialog::getOpenFileName(this,
                                                      QStringLiteral("Choose MPD config"),
                                                      startPath.isEmpty() ? QDir::homePath() : startPath,
                                                      QStringLiteral("MPD config (*.conf);;All files (*)"));
    if (path.isEmpty()) {
        return;
    }

    QString error;
    const MpdConfig config = MpdConfigParser::parseFile(path, &error);
    if (config.musicDirectory.isEmpty()) {
        QMessageBox::warning(this,
                             QStringLiteral("MPD source"),
                             error.isEmpty()
                                 ? QStringLiteral("Could not find music_directory in %1").arg(path)
                                 : QStringLiteral("%1\n%2").arg(path, error));
        return;
    }

    m_librarySettings->setSetting(QStringLiteral("mpd.configPath"), path);
    m_librarySettings->setSetting(QStringLiteral("mpd.musicDirectory"), config.musicDirectory);
    m_librarySettings->setSetting(QStringLiteral("mpd.playlistDirectory"), config.playlistDirectory);
    if (m_catalogueRefresh) m_catalogueRefresh->start();
    statusBar()->showMessage(QStringLiteral("MPD music directory: %1").arg(config.musicDirectory), 5000);
}

void MainWindow::importMpdLibraryMetadata()
{
    MpdImportRequest request;
    request.musicDirectory = mpdMusicDirectory();
    request.configPath = m_librarySettings->setting(QStringLiteral("mpd.configPath"));
    request.host = m_librarySettings->setting(QStringLiteral("mpd.host"), QStringLiteral("127.0.0.1"));
    request.port = static_cast<quint16>(m_librarySettings->setting(QStringLiteral("mpd.port"), QStringLiteral("6600")).toUShort());
    if (request.musicDirectory.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("MPD import"), QStringLiteral("Configure an MPD source first."));
        return;
    }
    m_core->post([request](AppCore &core) { core.importService()->importMpd(request); });
}


void MainWindow::onLibrarySourceChanged(int index)
{
    cancelLibraryFilePlayback();
    rememberCurrentSourceSelection();
    m_hasConfirmedArtists = false;
    m_confirmedAlbumsArtist.clear();
    m_confirmedTracksArtist.clear();
    m_confirmedTracksAlbumFilter.clear();
    m_artistSidebar->clearLoadError();
    m_albumFailureBanner->clearError();
    m_trackFailureBanner->clearError();
    if (m_musicExplorerView) m_musicExplorerView->clearAlbumLoadError();
    if (m_libraryReader->readsLocalCatalogue()) {
        ++m_catalogueEpoch;
        clearPendingReveal();
        m_visibleAlbums.clear();
        m_artistSidebar->setArtists({});
        m_albumGrid->setAlbums({});
        m_trackTable->setTracks({});
        if (m_musicExplorerView) m_musicExplorerView->setAlbums({});
        for (auto *context : {m_artistRequests, m_albumRequests, m_trackRequests})
            m_libraryReader->supersede(context, ++m_readRevisions[context]);
    }
    m_librarySource = (index == 1) ? LibrarySource::Mpd : LibrarySource::Local;
    m_artistSidebar->setGroupingAvailable(browsingLocalCatalogue());
    const bool local = m_librarySource == LibrarySource::Local;
    m_core->post([local](AppCore &core) { core.scanService()->setLocalSource(local); core.ratingSyncService()->setLocalSource(local); });

    if (m_librarySource == LibrarySource::Mpd && m_mpdSourceId <= 0) {
        m_artistSidebar->setMpdAvailable(false);
        m_currentArtist.clear();
        m_selectedAlbumTitles.clear();
        m_selectedAlbumTitle.clear();
        m_loadedPanelArtist.clear();
        m_loadedPanelAlbumFilter.clear();
        m_loadedPanelSource = m_librarySource;
        rememberCurrentSourceSelection();
        m_albumGrid->setAlbums({});
        if (m_musicExplorerView != nullptr) {
            m_musicExplorerView->setAlbums({});
        }
        m_trackTable->setTracks({});
        saveExplorerState();
        statusBar()->showMessage(QStringLiteral("No MPD source configured. Use the menu to configure and import."), 5000);
        return;
    }

    restoreCurrentSourceSelection();
    saveExplorerState();
    refreshArtists();
}

QString MainWindow::mpdMusicDirectory() const
{
    const QString setting = m_librarySettings->setting(QStringLiteral("mpd.musicDirectory"));
    if (!setting.isEmpty()) {
        return setting;
    }

    const QString configPath = m_librarySettings->setting(QStringLiteral("mpd.configPath"));
    if (!configPath.isEmpty()) {
        QString error;
        const MpdConfig config = MpdConfigParser::parseFile(configPath, &error);
        Q_UNUSED(error)
        if (!config.musicDirectory.isEmpty()) {
            return config.musicDirectory;
        }
    }

    for (const QString &candidate : MpdConfigParser::defaultConfigCandidates()) {
        if (!QFileInfo::exists(candidate)) {
            continue;
        }
        QString error;
        const MpdConfig config = MpdConfigParser::parseFile(candidate, &error);
        Q_UNUSED(error)
        if (!config.musicDirectory.isEmpty()) {
            return config.musicDirectory;
        }
    }

    return {};
}


void MainWindow::configureListenBrainz() { m_core->post([](AppCore &core) { core.reconfigureScrobblers(); }); }


void MainWindow::manageScrobblers() { showScrobblingDialog(ScrobblingDialog::Tab::Scrobblers); }

void MainWindow::showListeningHistory() { showScrobblingDialog(ScrobblingDialog::Tab::History); }

void MainWindow::showScrobblingDialog(ScrobblingDialog::Tab tab)
{
    ScrobblersPanel::Callbacks callbacks;
    callbacks.openCredentials = [this](const ScrobbleDestination &destination) {
        showScrobbleCredentials(*m_core, m_openScrobblersPanel, destination);
    };
    if (m_libraryWriter) {
        callbacks.removeDestination = [this](const QString &id) {
            m_core->removeScrobbleDestination(id, *m_libraryWriter);
        };
    }
    callbacks.credentialStatus = [this](const QString &id, QObject *context, std::function<void(QString)> done) {
        m_core->post([owner = QPointer<QObject>(context), id, done = std::move(done)](AppCore &core) {
            core.scrobbleCredentialStatus(id, [owner, done](ScrobbleSessions::Status status) {
                if (!owner) return;
                QMetaObject::invokeMethod(owner, [owner, done, status] {
                    if (!owner) return;
                    const bool legacy = status.legacyActive;
                    const QString text = status.result == ScrobbleSessions::Result::Ok
                        ? legacy ? QStringLiteral("Legacy copy") : QStringLiteral("Credential available")
                        : status.result == ScrobbleSessions::Result::Missing && status.environmentActive
                            ? QStringLiteral("Environment variable")
                            : scrobbleStorageOutcome(status.result);
                    done(text);
                }, Qt::QueuedConnection);
            });
        });
    };
    callbacks.testCredential = [this](const QString &id, quint64 requestId, const QString &apiRoot) {
        m_core->post([id, requestId, apiRoot](AppCore &core) { core.testScrobbleCredential(id, requestId, apiRoot); });
    };
    callbacks.saveDestination = [this](const ScrobbleDestination &destination, bool newDestination) {
        m_core->post([destination, newDestination](AppCore &core) {
            core.saveScrobbleDestination(destination, newDestination);
        });
    };
    callbacks.readOffline = [this]() { return scrobbleOffline(); };
    callbacks.writeOffline = [this](bool offline) {
        setScrobbleOffline(offline);
        // The same switch lives in the Scrobblers menu; keep the two in step.
        m_playerBar->setScrobbleOffline(offline);
    };
    callbacks.openLastFmSettings = [this]() { showLastFmSettings(); };

    const ScrobbleDestinationSet destinations = m_core->scrobbleDestinations();
    auto *scrobblers = new ScrobblersPanel(destinations, m_libraryReader, callbacks);
    auto *history = new ListeningHistoryPanel(m_libraryReader, m_libraryWriter, destinations);

    if (m_state != nullptr) {
        bool ok = false;
        const int saved = m_state->setting(QStringLiteral("listeningHistory.rowHeight")).toInt(&ok);
        if (ok && saved > 0) {
            history->setRowHeight(saved);
        }
    }
    connect(history, &ListeningHistoryPanel::rowHeightChanged, this, [this](int height) {
        if (m_state != nullptr) {
            m_state->setSetting(QStringLiteral("listeningHistory.rowHeight"), QString::number(height));
        }
    });
    connect(history, &ListeningHistoryPanel::backlogChanged, this, [this](const QString &service, int changedCount) {
        updateScrobbleBacklogActions();
        if (changedCount > 0) {
            triggerScrobbleUpload(service);
        }
    });
    connect(history, &ListeningHistoryPanel::statusMessageRequested, this,
            [this](const QString &message, int timeoutMs) { statusBar()->showMessage(message, timeoutMs); });
    connect(history, &ListeningHistoryPanel::forgetBehaviorRequested, this,
            [this](const Track &track, bool includeImportedListens) {
                const QString path = track.path;
                const QString title = track.title.trimmed().isEmpty() ? track.filename : track.title.trimmed();
                m_core->queryValue(this, [path, includeImportedListens](AppCore &core) { return core.forgetTrackBehaviorForSong(path, includeImportedListens); },
                    [this, title](Async::Result<int> result) {
                        if (result.ok()) statusBar()->showMessage(QStringLiteral("Forgot %1 listening behavior rows for \"%2\"").arg(*result.value).arg(title), 5000);
                    });
            });

    // Last.fm can enable or disable itself from its own settings while this
    // window is open; the panel has to hear about it or its next save writes
    // the state back.
    m_openScrobblersPanel = scrobblers;
    connect(m_core, &CoreClient::scrobbleCredentialsChanged, scrobblers, &ScrobblersPanel::refreshCredentialStatus);
    ScrobblingDialog dialog(scrobblers, history, this);
    const auto reportRemoval = [this, scrobblers](const QString &id, ScrobbleRemovalStatus status) {
        using Stage = ScrobbleRemovalStatus::Stage;
        QString error;
        switch (status.stage) {
        case Stage::HistoryQueueFailed:
            error = QStringLiteral("History storage is unavailable. The credential and delivery records were kept. "
                                   "Try removing again.");
            break;
        case Stage::CredentialFailed:
            error = QStringLiteral("Could not confirm credential removal. Delivery records were kept. %1")
                        .arg(scrobbleStorageOutcome(status.credential));
            break;
        case Stage::HistoryFailed:
            error = QStringLiteral("The credential was removed. Delivery records could not be discarded. Try removing again.");
            break;
        case Stage::ConfigurationFailed:
            error = QStringLiteral("The credential and delivery records were removed. The configuration could not be saved. "
                                   "Try removing again.");
            break;
        case Stage::Removing:
        case Stage::Removed:
            break;
        }
        scrobblers->reportRemoval(id, status.stage == Stage::Removing, error, m_core->scrobbleDestinations());
    };
    connect(m_core, &CoreClient::scrobbleRemovalChanged, scrobblers, reportRemoval);
    const auto &removals = m_core->scrobbleRemovals();
    for (auto it = removals.cbegin(); it != removals.cend(); ++it) reportRemoval(it.key(), it.value());
    dialog.showTab(tab);
    // Test results come back from the worker thread; route them to the panel
    // for as long as the window is open.
    const auto connection = connect(m_core, &CoreClient::scrobbleTokenValidated, scrobblers,
                                    &ScrobblersPanel::reportTestResult);
    dialog.exec();
    disconnect(connection);
    m_openScrobblersPanel = nullptr;

    // Editing was applied as it went; this covers the last edit if a field was
    // still focused when the window closed.
    configureListenBrainz();
    configureLastFm();
    updateScrobbleBacklogActions();
}

QString MainWindow::scrobbleDestinationName(const QString &destinationId) const
{
    const ScrobbleDestinationSet destinations = m_core->scrobbleDestinations();
    if (const ScrobbleDestination *destination = destinations.find(destinationId)) {
        return destination->name;
    }
    return destinationId;
}

void MainWindow::setScrobbleDestinationEnabled(const QString &destinationId, bool enabled)
{
    m_core->post([destinationId, enabled](AppCore &core) {
        auto destinations = core.scrobbleDestinations();
        if (destinations.setEnabled(destinationId, enabled))
            core.saveScrobbleDestination(*destinations.find(destinationId), false);
    });
    if (m_openScrobblersPanel != nullptr) {
        m_openScrobblersPanel->adoptEnabledState(destinationId, enabled);
    }
}

void MainWindow::triggerScrobbleUpload(const QString &service)
{
    m_core->post([service](AppCore &core) {
        ScrobbleUploadDispatcher::dispatch(core.scrobbleDestinations(), service,
            [&core] { QMetaObject::invokeMethod(core.lastFmScrobbler(), "uploadBacklog", Qt::QueuedConnection); },
            [&core](const QString &id) { core.listenBrainzHub()->uploadBacklog(id); });
    });
}


void MainWindow::updateScrobbleBacklogActions()
{
    updateBackfillStatusDisplay();
    // Every path that changes a backlog comes through here, including a worker
    // finishing an upload, so this is where an open panel learns its pending
    // counts have moved.
    if (m_openScrobblersPanel != nullptr) {
        m_openScrobblersPanel->refreshPendingCounts();
    }
}

void MainWindow::updateBackfillStatusDisplay()
{
    m_core->queryValue(this, [](AppCore &core) {
        return std::make_pair(core.backfillStatus(), core.canResumeListenBrainzBackfill());
    }, [this](auto result) {
        if (!result.ok()) return;
        const auto &status = result.value->first;
    const bool isListenBrainz = status.service == ListenHistoryStore::ListenBrainz;

    QString text;
    if (status.running) {
        const QLocale locale;
        // The cumulative DB count reads correctly across resume cycles; the
        // per-run inserted counter restarts at zero on every resume.
        QString stored = locale.toString(status.storedTotal > 0 ? status.storedTotal : status.inserted);
        if (status.totalListens > 0) {
            stored += QStringLiteral(" of ~%1").arg(locale.toString(status.totalListens));
        }
        text = QStringLiteral("%1: %2 processed · %3 stored")
                   .arg(isListenBrainz ? QStringLiteral("ListenBrainz import") : QStringLiteral("Last.fm sync"),
                        locale.toString(status.processed), stored);
        if (status.reachedTs > 0) {
            text += QStringLiteral(" · reached %1")
                        .arg(QDateTime::fromSecsSinceEpoch(status.reachedTs).toString(QStringLiteral("MMM yyyy")));
        }
    } else if (!status.lastMessage.isEmpty()) {
        text = status.lastMessage;
    }

        if (m_backfillWasRunning && !status.running && !status.lastMessage.isEmpty()) statusBar()->showMessage(status.lastMessage, 6000);
        m_backfillWasRunning = status.running;
        m_playerBar->setBackfillStatus(status.running, text, result.value->second);
    });
}


bool MainWindow::scrobbleOffline() const
{
    return m_core->scrobbleOffline();
}

QString MainWindow::listenHistoryPath() const
{
    // History is durable, user-owned data like the library itself, so it lives
    // in the data dir rather than the (resettable) state dir.
    return m_core->environment().historyPath.path();
}

void MainWindow::setScrobbleOffline(bool offline)
{
    m_core->post([offline](AppCore &core) { core.setScrobbleOffline(offline); });
    statusBar()->showMessage(offline ? QStringLiteral("Scrobble uploads paused, listens are buffered locally")
                                     : QStringLiteral("Scrobble uploads resumed, sending buffered listens"),
                             5000);
}

QString MainWindow::lastFmApiKey() const
{
    return m_core ? m_core->lastFmApplicationCredentials().first : QString();
}

QString MainWindow::lastFmSharedSecret() const
{
    return m_core ? m_core->lastFmApplicationCredentials().second : QString();
}

bool MainWindow::hasDefaultLastFmCredentials() const
{
    // Returns true when env vars or build-time defaults supply both key and secret
    // (without consulting the DB — those are user overrides, not "defaults").
    const auto fromEnvOrDefault = [](const char *envVar, const std::string &buildDefault) {
        QString v = QString::fromLocal8Bit(qgetenv(envVar)).trimmed();
        if (v.isEmpty()) {
            v = QString::fromStdString(buildDefault).trimmed();
        }
        return v;
    };
    return !fromEnvOrDefault("LASTFM_API_KEY", LastFmCredentials::defaultApiKey()).isEmpty()
        && !fromEnvOrDefault("LASTFM_SHARED_SECRET", LastFmCredentials::defaultSharedSecret()).isEmpty();
}

void MainWindow::configureLastFm() { m_core->post([](AppCore &core) { core.reconfigureScrobblers(); }); }

void MainWindow::showLastFmSettings()
{
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Last.fm settings"));

    auto *layout = new QVBoxLayout(&dialog);

    // --- Status label ---
    auto *status = new QLabel(&dialog);
    layout->addWidget(status);

    // --- Single login/logout button ---
    // State machine: Disconnected → Login flow, Connected → Confirm logout.
    // A small shared struct keeps the confirm-timer and flag alive across lambdas.
    struct ButtonState {
        QTimer *confirmTimer = nullptr;
        bool confirming = false;
    };
    auto state = std::make_shared<ButtonState>();

    auto *actionButton = new QPushButton(&dialog);
    auto *buttonRow = new QHBoxLayout;
    buttonRow->addWidget(actionButton);
    buttonRow->addStretch();
    layout->addLayout(buttonRow);

    state->confirmTimer = new QTimer(&dialog);
    state->confirmTimer->setSingleShot(true);
    state->confirmTimer->setInterval(3000);

    SettingsMirror *scrobbleSettings = (m_core && m_core->environment().scrobbleSettings)
        ? m_core->environment().scrobbleSettings.get()
        : m_librarySettings;

    // --- Credentials drawer ---
    // Collapsed by default when fallback sources supply both key and secret;
    // expanded otherwise so users who must supply their own see the fields.
    using Fallback = CoreClient::LastFmApplicationFallback;
    const Fallback keyFallback = m_core
        ? m_core->lastFmApplicationFallback(QStringLiteral("lastfm.apiKey"))
        : Fallback::None;
    const Fallback secretFallback = m_core
        ? m_core->lastFmApplicationFallback(QStringLiteral("lastfm.sharedSecret"))
        : Fallback::None;
    const bool hasFallbackCredentials =
        keyFallback != Fallback::None && secretFallback != Fallback::None;
    const auto placeholderFor = [](Fallback fallback, const QString &requiredCopy) {
        switch (fallback) {
        case Fallback::RetainedProfile:
            return QStringLiteral("Using retained profile setting (leave blank)");
        case Fallback::Environment:
            return QStringLiteral("Using environment setting (leave blank)");
        case Fallback::BuiltInDefault:
            return QStringLiteral("Using built-in default (leave blank)");
        case Fallback::None:
            return requiredCopy;
        }
        Q_UNREACHABLE();
    };
    const QString keyPlaceholder = placeholderFor(keyFallback, QStringLiteral("Required: your Last.fm API key"));
    const QString secretPlaceholder = placeholderFor(secretFallback, QStringLiteral("Required: your Last.fm shared secret"));

    auto *drawerToggle = new QToolButton(&dialog);
    drawerToggle->setObjectName(QStringLiteral("lastfm.credentialsDrawerToggle"));
    drawerToggle->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    drawerToggle->setText(QStringLiteral("API credentials"));
    drawerToggle->setCheckable(true);
    drawerToggle->setChecked(!hasFallbackCredentials);
    drawerToggle->setArrowType(drawerToggle->isChecked() ? Qt::DownArrow : Qt::RightArrow);
    layout->addWidget(drawerToggle);

    auto *credWidget = new QWidget(&dialog);
    auto *form = new QFormLayout(credWidget);
    form->setContentsMargins(16, 0, 0, 0);
    auto *apiKey = new QLineEdit(scrobbleSettings->setting(QStringLiteral("lastfm.apiKey")), credWidget);
    auto *sharedSecret = new QLineEdit(scrobbleSettings->setting(QStringLiteral("lastfm.sharedSecret")), credWidget);
    apiKey->setObjectName(QStringLiteral("lastfm.apiKey"));
    sharedSecret->setObjectName(QStringLiteral("lastfm.sharedSecret"));
    apiKey->setPlaceholderText(keyPlaceholder);
    sharedSecret->setPlaceholderText(secretPlaceholder);
    sharedSecret->setEchoMode(QLineEdit::Password);
    form->addRow(QStringLiteral("API key"), apiKey);
    form->addRow(QStringLiteral("Shared secret"), sharedSecret);
    credWidget->setVisible(!hasFallbackCredentials);
    layout->addWidget(credWidget);

    connect(drawerToggle, &QToolButton::toggled, credWidget, [drawerToggle, credWidget](bool open) {
        credWidget->setVisible(open);
        drawerToggle->setArrowType(open ? Qt::DownArrow : Qt::RightArrow);
        if (auto *w = drawerToggle->window()) {
            w->adjustSize();
        }
    });

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    auto *storage = scrobbleStorageChoices(&dialog);
    auto *storageRow = new QHBoxLayout;
    storageRow->addWidget(storage);
    auto *manage = new QPushButton(QStringLiteral("Credentials…"), &dialog);
    manage->setObjectName(QStringLiteral("lastfm.credentials"));
    auto *rotate = new QPushButton(QStringLiteral("Authorize again"), &dialog);
    rotate->setObjectName(QStringLiteral("lastfm.rotate"));
    storageRow->addWidget(manage);
    storageRow->addWidget(rotate);
    storageRow->addStretch();
    layout->insertLayout(2, storageRow);
    actionButton->setObjectName(QStringLiteral("lastfm.accountAction"));
    status->setTextFormat(Qt::PlainText);
    status->setObjectName(QStringLiteral("lastfm.accountStatus"));
    const auto id = ScrobbleDestinationConfig::lastFmId();
    const auto current = std::make_shared<std::optional<ScrobbleSessions::Status>>();
    const auto refreshing = std::make_shared<quint64>(0);

    const auto refreshStatus = [this, &dialog, id, current, refreshing, status, actionButton, rotate, storage, state] {
        const auto revision = ++*refreshing;
        auto reply = [owner = QPointer<QDialog>(&dialog), current, refreshing, revision, status, actionButton,
                      rotate, storage, state](ScrobbleSessions::Status view) {
            if (!owner) return;
            QMetaObject::invokeMethod(owner, [owner, current, refreshing, revision, status, actionButton,
                                             rotate, storage, state, view] {
                if (!owner || revision != *refreshing) return;
                *current = view;
                state->confirming = false;
                state->confirmTimer->stop();
                const bool owned = view.backend.has_value() || view.legacyActive;
                const bool connected = view.result == ScrobbleSessions::Result::Ok;
                status->setText(connected && !view.account.isEmpty() ? QStringLiteral("Connected as %1").arg(view.account)
                                                                 : scrobbleStorageOutcome(view.result));
                const bool canLogIn = !view.legacyActive
                    && (!view.backend || view.result == ScrobbleSessions::Result::Missing);
                actionButton->setText(canLogIn ? QStringLiteral("Log in to Last.fm") : QStringLiteral("Log out"));
                actionButton->setEnabled(view.result != ScrobbleSessions::Result::Busy);
                rotate->setEnabled(view.backend.has_value() && connected);
                storage->setEnabled(!owned);
                if (view.backend) storage->setCurrentIndex(storage->findData(static_cast<int>(*view.backend)));
            }, Qt::QueuedConnection);
        };
        m_core->post([id, reply](AppCore &core) { core.scrobbleCredentialStatus(id, reply); });
    };
    actionButton->setEnabled(false);
    rotate->setEnabled(false);
    refreshStatus();

    const auto persistCredentials = [this, scrobbleSettings, apiKey, sharedSecret]() {
        scrobbleSettings->setSetting(QStringLiteral("lastfm.apiKey"), apiKey->text().trimmed());
        scrobbleSettings->setSetting(QStringLiteral("lastfm.sharedSecret"), sharedSecret->text().trimmed());
        configureLastFm();
    };
    const auto login = [this, persistCredentials, actionButton, rotate, status, storage, refreshing] {
        persistCredentials();
        const auto [key, secret] = m_core->lastFmApplicationCredentials();
        if (key.isEmpty() || secret.isEmpty()) {
            status->setText(QStringLiteral("Enter a Last.fm API key and shared secret first."));
            return;
        }
        ++*refreshing;
        actionButton->setEnabled(false);
        rotate->setEnabled(false);
        storage->setEnabled(false);
        status->setText(QStringLiteral("Waiting for browser authorization…"));
        m_core->post([backend = selectedScrobbleStorage(storage)](AppCore &core) {
            core.startLastFmAuthentication(backend);
        });
    };

    connect(manage, &QPushButton::clicked, &dialog, [this, &dialog, id, refreshStatus] {
        const auto destinations = m_core->scrobbleDestinations();
        if (const auto *destination = destinations.find(id))
            showScrobbleCredentials(*m_core, &dialog, *destination);
        refreshStatus();
    });
    connect(rotate, &QPushButton::clicked, &dialog, login);
    connect(state->confirmTimer, &QTimer::timeout, &dialog, [actionButton, state] {
        state->confirming = false;
        actionButton->setText(QStringLiteral("Log out"));
    });
    connect(actionButton, &QPushButton::clicked, &dialog,
            [this, &dialog, login, id, current, actionButton, status, state, refreshStatus] {
        if (!*current) return;
        if (!(*current)->legacyActive && (!(*current)->backend || (*current)->result == ScrobbleSessions::Result::Missing)) {
            login();
        } else if (!state->confirming) {
            state->confirming = true;
            actionButton->setText(QStringLiteral("Click again to log out"));
            state->confirmTimer->start();
        } else {
            state->confirmTimer->stop();
            actionButton->setEnabled(false);
            m_core->post([owner = QPointer<QDialog>(&dialog), id, status, actionButton, refreshStatus](AppCore &core) {
                core.disconnectScrobbleCredential(id, [owner, status, actionButton, refreshStatus](auto result) {
                    if (!owner) return;
                    QMetaObject::invokeMethod(owner, [owner, status, actionButton, refreshStatus, result] {
                        if (!owner) return;
                        if (result == ScrobbleSessions::Result::Ok) refreshStatus();
                        else {
                            status->setText(scrobbleStorageOutcome(result));
                            actionButton->setText(QStringLiteral("Log out"));
                            actionButton->setEnabled(true);
                        }
                    }, Qt::QueuedConnection);
                });
            });
        }
    });

    connect(m_core, &CoreClient::scrobbleCredentialsChanged, &dialog, [id, refreshStatus](const QString &changed) {
        if (changed.isEmpty() || changed == id) refreshStatus();
    });
    connect(m_core, &CoreClient::lastFmAuthenticationSucceeded, &dialog, [this, id, refreshStatus](const QString &) {
        if (m_openScrobblersPanel) m_openScrobblersPanel->adoptEnabledState(id, true);
        refreshStatus();
    });
    connect(m_core, &CoreClient::lastFmAuthenticationFailed, &dialog,
            [status, actionButton, rotate, storage, current](const QString &message) {
        status->setText(message);
        const auto view = current->value_or(ScrobbleSessions::Status{});
        actionButton->setEnabled(true);
        rotate->setEnabled(view.backend && view.result == ScrobbleSessions::Result::Ok);
        storage->setEnabled(!view.backend && !view.legacyActive);
    });

    dialog.exec();
    persistCredentials();
    m_core->post([](AppCore &core) { core.cancelLastFmAuthentication(); });
}

void MainWindow::presentNowPlaying(const Track &track)
{
    Track displayed = track;
    m_ratingSyncController->applyOptimisticRating(displayed);
    const QString title = displayed.title.isEmpty() ? displayed.filename : displayed.title;
    const QString artist = displayed.artistName.trimmed();
    const QString album = displayed.albumTitle.trimmed();
    QString subtitle;
    if (!artist.isEmpty() && !album.isEmpty()) {
        subtitle = QStringLiteral("%1 - %2").arg(artist, album);
    } else if (!artist.isEmpty()) {
        subtitle = artist;
    } else {
        subtitle = album;
    }
    const QString displayDate = trackdisplay::date(displayed);
    bool isNumericYear = false;
    const int yearValue = displayDate.left(4).toInt(&isNumericYear);
    if (isNumericYear && yearValue > 0) {
        if (!subtitle.isEmpty()) {
            subtitle += QStringLiteral(" (%1)").arg(displayDate);
        } else {
            subtitle = displayDate;
        }
    }
    m_playerBar->setTrackInfo(title, subtitle, displayed.effectiveRating0To100);
    m_ratingSyncController->presentTrack(track);
    const auto &snapshot = m_core->snapshot();
    const bool unverified = snapshot.unverifiedRendition
        && displayed.queueOccurrenceId == snapshot.currentTrack.queueOccurrenceId;
    if (unverified) snapshot.unverifiedRendition->setDisplayProperties(displayed);
    m_rightSidebar->setTrackInfo(displayed, unverified);
    // MPRIS is NOT mirrored here: AppCore's currentTrackChanged wiring owns
    // that (MprisService::setTrack re-queries the DB per call). Rating updates
    // outside a track change must push it explicitly at the call site.
}

void MainWindow::presentTrack(const Track &track, bool notifyScrobbler)
{
    updateCurrentAlbumArt();
    presentNowPlaying(track);
    m_playerBar->setPosition(0, track.durationMs);
    refreshPlaylistNowPlaying();
    if (m_catalogueView) m_catalogueView->setPlayingTrackPath(track.path);
    if (notifyScrobbler) {
        const QString title = track.title.isEmpty() ? track.filename : track.title;
        const auto message = track.hasServiceSource() ? QStringLiteral("Opening %1") : QStringLiteral("Playing %1");
        statusBar()->showMessage(message.arg(title), 3000);
    }
}

// In-place metadata/rating refresh of the current track: update displays
// without resetting the position readout or scrobble state.
void MainWindow::presentCurrentTrackUpdate(const Track &track)
{
    // A metadata edit can change the cover of the same path.
    updateCurrentAlbumArt(/*keepShown=*/true);
    presentNowPlaying(track);
}

void MainWindow::clearPresentedTrack()
{
    m_playerBar->setTrackText({});
    m_ratingSyncController->presentTrack({});
    updateCurrentAlbumArt();
    m_rightSidebar->setTrackInfo({});
    refreshPlaylistNowPlaying();
    if (m_catalogueView) m_catalogueView->setPlayingTrackPath({});
    // AppCore handles MPRIS clearing.
    savePlaybackState(true);
}

void MainWindow::onPlayerIndexChanged(int index, bool userInitiated)
{
    m_queueStore->setCurrentIndex(index);
    // A play the user started moves the queue cursor to the playing row without
    // recentering, so a row played from the visible queue stays where it is.
    if (userInitiated) {
        m_rightSidebar->setCurrentIndex(index);
        m_rightSidebar->followCurrentPlaying();
        if (m_mainView == MainView::Queue) {
            ensureQueueScreen()->followCurrentPlaying();
        }
    }
    maybeAutoplayQueueTopUp();
    scheduleQueueStateSave();
}

void MainWindow::appendAndPlayTrack(const Track &track)
{
    cancelLibraryFilePlayback();
    if (track.localCatalogue) {
        validateCatalogueTracks({track}, [this, intent = m_playbackIntent](QVector<Track> current) {
            if (intent != m_playbackIntent || current.isEmpty()) return;
            const auto &file = current.first();
            if (file.sampleRateHz <= 0 && file.channels <= 0) {
                statusBar()->showMessage(QStringLiteral("Could not play %1. No playable audio metadata is available")
                    .arg(file.filename), 8000);
                return;
            }
            m_player->appendAndPlay(file);
        });
        return;
    }
    if (track.localFile) {
        if (!m_libraryReader->readsLocalCatalogue() || m_librarySourcesChanging) {
            statusBar()->showMessage(QStringLiteral("This library file is no longer available"), 8000);
            return;
        }
        m_libraryFilePlay = LibraryFilePlay{QUuid::createUuid(), track};
        readLibraryFileForPlayback(false);
        return;
    }
    if (m_libraryReader->readsLocalCatalogue() && !track.hasServiceSource() && !track.mpdCatalogue) {
        if (m_librarySourcesChanging) {
            statusBar()->showMessage(QStringLiteral("Library sources are updating; try again"), 5000);
            return;
        }
        if (track.path.isEmpty()) {
            statusBar()->showMessage(QStringLiteral("No playable audio metadata is available"), 8000);
            return;
        }
        auto cancel = std::make_shared<std::atomic_bool>(false);
        m_adHocPlayCancel = cancel;
        const auto intent = m_playbackIntent;
        const QString filename = track.filename.isEmpty() ? QFileInfo(track.path).fileName() : track.filename;
        m_core->admitLocalFiles(this, {track.path},
            [this, intent, filename](AppCore::LocalFileAdmissionResult result) {
                if (intent != m_playbackIntent) return;
                m_adHocPlayCancel.reset();
                if (!result.error.isEmpty()) {
                    statusBar()->showMessage(QStringLiteral("Could not play %1. %2").arg(filename, result.error), 8000);
                    return;
                }
                if (result.items.isEmpty() || !result.items.front().track) {
                    const QString reason = !result.items.isEmpty() && !result.items.front().error.isEmpty()
                        ? result.items.front().error : QStringLiteral("No playable audio metadata is available");
                    statusBar()->showMessage(QStringLiteral("Could not play %1. %2").arg(filename, reason), 8000);
                    return;
                }
                m_player->appendAndPlay(*result.items.front().track);
            }, std::move(cancel));
        return;
    }
    m_player->appendAndPlay(track);
}

void MainWindow::readLibraryFileForPlayback(bool fillFinished)
{
    const auto request = m_libraryFilePlay->request;
    m_libraryReader->localFileForPlayback(m_libraryFilePlayRequests, m_playbackIntent, m_libraryFilePlay->selection,
        [this, request, fillFinished](auto result) {
            if (!m_libraryFilePlay || m_libraryFilePlay->request != request) return;
            if (!result.ok()) {
                refuseLibraryFilePlayback(result.error.message.isEmpty()
                    ? QStringLiteral("The library file could not be read") : result.error.message);
                return;
            }
            if (!*result.value) {
                refuseLibraryFilePlayback(QStringLiteral("This library file is no longer available"));
                return;
            }
            auto &[file, pending] = **result.value;
            if (!pending && (file.sampleRateHz > 0 || file.channels > 0)) {
                cancelLibraryFilePlayback();
                m_player->appendAndPlay(file);
                return;
            }
            if (!pending || fillFinished) {
                refuseLibraryFilePlayback(QStringLiteral("No playable audio metadata is available"));
                return;
            }
            statusBar()->showMessage(QStringLiteral("Reading this library file's metadata"));
            m_core->query(this, [request, path = file.path](AppCore &core) {
                core.scanService()->requestPriorityMetadata(path, request);
                return QJsonObject{};
            }, [this, request](auto reply) {
                if (!reply.ok() && m_libraryFilePlay && m_libraryFilePlay->request == request)
                    refuseLibraryFilePlayback(QStringLiteral("The metadata read could not be started"));
            });
        });
}

void MainWindow::cancelLibraryFilePlayback()
{
    ++m_playbackIntent;
    if (m_adHocPlayCancel) {
        m_adHocPlayCancel->store(true, std::memory_order_release);
        m_adHocPlayCancel.reset();
    }
    if (!m_libraryFilePlay) return;
    m_libraryFilePlay.reset();
    m_libraryReader->supersede(m_libraryFilePlayRequests, m_playbackIntent);
    if (statusBar()->currentMessage() == QStringLiteral("Reading this library file's metadata"))
        statusBar()->clearMessage();
}

void MainWindow::refuseLibraryFilePlayback(const QString &reason)
{
    const auto filename = m_libraryFilePlay->selection.filename;
    cancelLibraryFilePlayback();
    statusBar()->showMessage(QStringLiteral("Could not play %1. %2").arg(filename, reason), 8000);
}

void MainWindow::playNextTracks(const QVector<Track> &tracks)
{
    m_player->playTracksNext(tracks);
}

void MainWindow::addTracksToQueue(const QVector<Track> &tracks)
{
    m_player->appendTracks(tracks);
}

void MainWindow::enqueueTracksFromUi(const QVector<Track> &tracks, QueueAddMode mode)
{
    if (mode == QueueAddMode::PlayNext || m_player->radioActive()) {
        playNextTracks(tracks);
    } else {
        addTracksToQueue(tracks);
    }
}

void MainWindow::moveQueueRows(const QVector<int> &rows, int destination)
{
    CoreCommand command; command.kind = CoreCommand::Kind::MoveRows; command.destination = destination;
    command.row.queueRevision = m_queueStore->revision();
    for (const int row : rows) command.rows.append(m_queueStore->rowRef(row));
    m_core->post(command);
}


void MainWindow::removeQueueRows(const QVector<int> &rows)
{
    CoreCommand command; command.kind = CoreCommand::Kind::RemoveRows;
    command.row.queueRevision = m_queueStore->revision();
    for (const int row : rows) command.rows.append(m_queueStore->rowRef(row));
    m_core->post(command);
}


void MainWindow::clearQueue()
{
    if (m_player->queue().isEmpty()) {
        return;
    }
    if (QMessageBox::question(this, QStringLiteral("Clear queue"),
                              QStringLiteral("Are you sure?\nThis action will wipe the current queue."))
        != QMessageBox::Yes) {
        return;
    }
    if (QMessageBox::question(this, QStringLiteral("Clear queue"),
                              QStringLiteral("Are you really sure you want to wipe the current queue?"))
        != QMessageBox::Yes) {
        return;
    }

    const bool keepCurrent = m_player->queueIndex() >= 0
        && !m_player->queue().at(m_player->queueIndex()).path.isEmpty();
    pushCurrentQueueToBacklog(QString());

    if (keepCurrent) {
        markQueueAsSpontaneous();
        m_player->clearKeepingCurrent();
        return;
    }

    m_queueSnapshotStore->setQueueIdentity({});
    m_player->clearAll();
}

void MainWindow::clearPlayNextPriority()
{
    m_player->collapsePlayNext();
    scheduleQueueStateSave();
}

void MainWindow::startRadioFromTracks(const QVector<Track> &tracks)
{
    QStringList paths;
    for (const auto &track : tracks) {
        if (!track.path.isEmpty()) paths.push_back(track.path);
    }
    startRadioFromSeeds(paths);
}

void MainWindow::startRadioFromSeeds(const QStringList &paths)
{
    if (paths.isEmpty()) return;
    beginQueueReplaceIntent();
    const QString missingMessage = paths.size() == 1
        ? QStringLiteral("Start Radio: that track is not in the library")
        : QStringLiteral("Start Radio: none of these tracks are in the library");
    const bool selected = bool(m_core->environment().localCatalogue);
    m_core->post([paths, missingMessage, selected](AppCore &core) {
        if (selected) {
            if (!core.startRadio(paths)) emit core.notice(missingMessage, 4000);
            return;
        }
        QStringList seeds;
        for (const auto &path : paths) {
            const auto track = core.database()->trackForPath(path);
            if (!track.path.isEmpty() && !track.missing) seeds.append(track.path);
        }
        seeds.removeDuplicates();
        if (seeds.isEmpty() || !core.startRadio(seeds)) {
            emit core.notice(missingMessage, 4000);
        }
    });
}


void MainWindow::startRadioFromSeed(const QString &path)
{
    startRadioFromSeeds(QStringList{path});
}

void MainWindow::startArtistRadio(const QString &artist)
{
    if (browsingLocalCatalogue() && artist.startsWith(QLatin1String("core-"))) {
        if (isArtistBrowseGroupMode(m_artistSidebar->groupMode())) {
            const QString sidebarName = m_artistSidebar->artistNameForKey(artist).trimmed();
            if (!sidebarName.isEmpty() && sidebarName != QLatin1String("Unknown artist")) {
                beginQueueReplaceIntent();
                CoreCommand command;
                command.kind = CoreCommand::Kind::StartArtistRadio;
                command.text = sidebarName;
                m_core->post(command);
                return;
            }
        }
        const quint64 intent = beginQueueReplaceIntent();
        readArtistTracks(artist, {}, [this, intent](const QVector<Track> &tracks) {
            if (intent != *m_queueReplaceRevision) return;
            if (!tracks.isEmpty()) {
                CoreCommand command;
                command.kind = CoreCommand::Kind::StartArtistRadio;
                command.text = tracks.first().albumArtistName;
                m_core->post(command);
            }
        });
        return;
    }
    if (artist.trimmed().isEmpty()) return;
    beginQueueReplaceIntent();
    CoreCommand command; command.kind = CoreCommand::Kind::StartArtistRadio; command.text = artist.trimmed(); m_core->post(command);
}

void MainWindow::applyTrackFlag(const Track &track, const QString &flag, bool on)
{
    if (track.path.isEmpty()) return;
    const bool hasHeldRecording = track.localCatalogue
        && (!track.localCatalogue->recording.isEmpty() || !track.localCatalogue->observedRecording.isEmpty());
    if (track.hasServiceSource() && m_core->environment().selectedHistory && !hasHeldRecording) {
        m_core->admitExtensionTracks(this, {track},
            [this, receiver = QPointer(this), flag, on](AppCore::LocalFileAdmissionResult admitted) {
                if (!receiver || admitted.items.isEmpty() || !admitted.items.front().track) {
                    if (receiver) statusBar()->showMessage(QStringLiteral("Could not prepare extension track for taste control"), 5000);
                    return;
                }
                applyTrackFlag(*admitted.items.front().track, flag, on);
            });
        return;
    }
    const auto routing = m_core ? m_core->serviceRouting() : nullptr;
    const QString flagKey = trackFlagCacheKey(track, routing.get());
    const auto ownerKey = track.hasServiceSource() ? extensionTrackOwnerKey(track, routing.get()) : std::nullopt;
    const QString recordingId = track.localCatalogue
        ? (!track.localCatalogue->recording.isEmpty()
               ? track.localCatalogue->recording
               : track.localCatalogue->observedRecording)
        : QString{};
    const auto key = qMakePair(flagKey, flag);
    const auto edit = ++m_flagWriteEpoch;
    auto it = m_pendingFlagEdits.find(key);
    if (it == m_pendingFlagEdits.end()) {
        PendingFlagEdit entry;
        entry.path = track.path;
        entry.ownerKey = ownerKey;
        entry.recordingId = recordingId;
        entry.extensionListingId = track.extensionListingId;
        entry.queueOccurrenceId = track.queueOccurrenceId;
        entry.serviceTrack = track.hasServiceSource();
        entry.confirmed = cachedTrackFlag(flagKey, flag);
        entry.desired = on;
        entry.editEpoch = edit;
        it = m_pendingFlagEdits.insert(key, entry);
    } else {
        it->path = track.path;
        if (ownerKey) it->ownerKey = ownerKey;
        if (!recordingId.isEmpty()) it->recordingId = recordingId;
        if (!track.extensionListingId.isEmpty()) it->extensionListingId = track.extensionListingId;
        if (!track.queueOccurrenceId.isEmpty()) it->queueOccurrenceId = track.queueOccurrenceId;
        it->serviceTrack = track.hasServiceSource();
        it->desired = on;
        it->editEpoch = edit;
    }
    m_trackFlags[flagKey][flag] = on;
    m_trackFlagWrites[flagKey][flag] = {edit, edit};
    if (!m_inFlightFlagKinds.contains(flag)) dispatchTrackFlagBatch(flag);
}

void MainWindow::dispatchTrackFlagBatch(const QString &flag)
{
    if (m_inFlightFlagKinds.contains(flag)) return;
    struct DispatchedEdit {
        QString flagKey;
        bool serviceTrack = false;
        bool value = false;
        quint64 editEpoch = 0;
    };
    QVector<DispatchedEdit> dispatched;
    for (auto it = m_pendingFlagEdits.begin(); it != m_pendingFlagEdits.end(); ++it) {
        if (it.key().second != flag || it->inFlight) continue;
        dispatched.push_back({it.key().first, it->serviceTrack, it->desired, it->editEpoch});
    }
    if (dispatched.isEmpty()) return;
    std::sort(dispatched.begin(), dispatched.end(), [](const DispatchedEdit &a, const DispatchedEdit &b) {
        return a.editEpoch != b.editEpoch ? a.editEpoch < b.editEpoch : a.flagKey < b.flagKey;
    });

    QVector<AppCore::TrackFlagEdit> edits;
    edits.reserve(dispatched.size());
    for (const auto &entry : dispatched) {
        auto it = m_pendingFlagEdits.find(qMakePair(entry.flagKey, flag));
        if (it == m_pendingFlagEdits.end()) continue;
        it->inFlight = true;
        it->inFlightValue = entry.value;
        it->inFlightEpoch = entry.editEpoch;
        edits.push_back({
            it->path.isEmpty() ? entry.flagKey : it->path,
            entry.value,
            it->ownerKey,
            it->recordingId,
            it->extensionListingId,
            it->queueOccurrenceId,
        });
    }
    if (edits.isEmpty()) return;

    m_inFlightFlagKinds.insert(flag);
    m_core->post([receiver = QPointer(this), flag, edits = std::move(edits), dispatched = std::move(dispatched)](AppCore &core) {
        core.setTrackFlagsForSongsAsync(flag, edits,
            [receiver, flag, dispatched](QVector<AppCore::TrackFlagEditResult> results) mutable {
                if (!receiver) return;
                QMetaObject::invokeMethod(receiver,
                    [receiver, flag, dispatched, results = std::move(results)]() mutable {
                        if (!receiver) return;
                        receiver->m_inFlightFlagKinds.remove(flag);
                        bool anyFailed = false;
                        for (qsizetype i = 0; i < dispatched.size(); ++i) {
                            const auto &entry = dispatched.at(i);
                            const auto key = qMakePair(entry.flagKey, flag);
                            auto active = receiver->m_pendingFlagEdits.find(key);
                            if (active == receiver->m_pendingFlagEdits.end()) continue;
                            active->inFlight = false;
                            const bool ok = i < results.size() && results.at(i).ok && !results.at(i).changedPaths.isEmpty();
                            if (!ok) {
                                if (active->editEpoch == entry.editEpoch) {
                                    const std::optional<bool> rollback = active->confirmed;
                                    receiver->m_pendingFlagEdits.erase(active);
                                    if (rollback.has_value()) {
                                        receiver->m_trackFlags[entry.flagKey][flag] = *rollback;
                                    } else {
                                        auto byKey = receiver->m_trackFlags.find(entry.flagKey);
                                        if (byKey != receiver->m_trackFlags.end()) {
                                            byKey->remove(flag);
                                            if (byKey->isEmpty()) {
                                                receiver->m_trackFlags.erase(byKey);
                                            }
                                        }
                                    }
                                    anyFailed = true;
                                }
                                continue;
                            }
                            active->confirmed = entry.value;
                            const auto committed = ++receiver->m_flagWriteEpoch;
                            const bool hasFollowUp = active->desired != active->confirmed;
                            if (entry.serviceTrack) {
                                auto &write = receiver->m_trackFlagWrites[entry.flagKey][flag];
                                if (entry.editEpoch >= write.edit) {
                                    write = {entry.editEpoch, committed};
                                    if (!hasFollowUp) receiver->m_trackFlags[entry.flagKey][flag] = entry.value;
                                }
                            } else {
                                for (const auto &changed : results.at(i).changedPaths) {
                                    auto &write = receiver->m_trackFlagWrites[changed][flag];
                                    if (entry.editEpoch < write.edit) continue;
                                    write = {entry.editEpoch, committed};
                                    if (changed == entry.flagKey && hasFollowUp) continue;
                                    receiver->m_trackFlags[changed][flag] = entry.value;
                                }
                            }
                            if (!hasFollowUp) {
                                receiver->m_pendingFlagEdits.erase(active);
                            }
                        }
                        if (anyFailed) {
                            receiver->statusBar()->showMessage(QStringLiteral("Could not update taste control"), 4000);
                        }
                        receiver->dispatchTrackFlagBatch(flag);
                    }, Qt::QueuedConnection);
            });
    });
}


void MainWindow::startMix(const QString &mode)
{
    beginQueueReplaceIntent();
    CoreCommand command; command.kind = CoreCommand::Kind::StartMix; command.text = mode; m_core->post(command);
}


void MainWindow::patchQueueTracksFromMetadata(const QVector<Track> &tracks)
{
    m_player->patchTracksFromMetadata(tracks);
}

void MainWindow::patchQueueRows(const QVector<int> &rows)
{
    for (int row : rows) {
        if (row < 0 || row >= m_player->queue().size()) {
            continue;
        }
        Track track = m_player->queue().at(row);
        m_ratingSyncController->applyOptimisticRating(track);
        m_queueStore->updateTrack(row, track);
    }
    if (!rows.isEmpty()) {
        if (m_panelSearch != nullptr) {
            m_panelSearch->refreshPanel(MainPanelId::Queue);
        }
        scheduleQueueStateSave();
    }
}

void MainWindow::refreshPlayNextRange()
{
    if (m_queueStore != nullptr) {
        m_queueStore->setPlayNextRange(m_player->queueIndex() + 1, m_player->playNextInsertIndex());
    }
}

void MainWindow::refreshQueueSourceDependentUi()
{
    // The "(don't save to playlist)" menu items and the playlist-mirror warning
    // only make sense while a playlist backs the queue; tell every view and gate
    // the "merge saved queue" action, which is never wanted in playlist mode.
    const bool playlistSourced = queueIsPlaylistSourced();
    if (m_trackTable != nullptr) m_trackTable->setQueueIsPlaylistSourced(playlistSourced);
    if (m_albumGrid != nullptr) m_albumGrid->setQueueIsPlaylistSourced(playlistSourced);
    if (m_musicExplorerView != nullptr) m_musicExplorerView->setQueueIsPlaylistSourced(playlistSourced);
    if (m_libraryFileExplorer != nullptr) m_libraryFileExplorer->setQueueIsPlaylistSourced(playlistSourced);
    if (m_freeRoamFileExplorer != nullptr) m_freeRoamFileExplorer->setQueueIsPlaylistSourced(playlistSourced);
    if (m_searchView != nullptr) m_searchView->setQueueIsPlaylistSourced(playlistSourced);
    if (m_playlistView != nullptr) m_playlistView->setQueueIsPlaylistSourced(playlistSourced);
    if (m_queueScreen != nullptr) {
        m_queueScreen->setPlaylistDiffStatus(playlistSourced,
                                             m_queueSnapshotStore->sourceName(),
                                             m_queueSnapshotStore->playlistDiffAdded(),
                                             m_queueSnapshotStore->playlistDiffRemoved(),
                                             m_queueSnapshotStore->playlistDiffMoved(),
                                             m_queueSnapshotStore->playlistDiffEphemeral(),
                                             m_queueSnapshotStore->playlistLiveMirror());
    }
    if (m_rightSidebar != nullptr) m_rightSidebar->setQueueIsPlaylistSourced(playlistSourced);
    if (m_playerBar != nullptr) m_playerBar->setMergeSavedQueueEnabled(!playlistSourced);
    refreshPlaylistNowPlaying();
}

void MainWindow::refreshPlaylistNowPlaying()
{
    if (m_playlistView == nullptr) {
        return;
    }
    const qint64 sourceId = queueIsPlaylistSourced() ? m_queueSnapshotStore->sourcePlaylistId() : 0;
    m_playlistView->setNowPlaying(m_player->currentTrack().path, sourceId);
}

void MainWindow::syncQueueState()
{
    QueueSnapshot snapshot = m_core->snapshot().queue;
    m_ratingSyncController->applyOptimisticRatings(snapshot.tracks);
    m_queueStore->setSnapshot(snapshot);
    loadTrackAnnotations(m_core->snapshot().queue.tracks, m_queueAnnotationRequests);
    if (m_panelSearch) m_panelSearch->refreshPanel(MainPanelId::Queue);
    refreshQueueSourceDependentUi();
}


void MainWindow::syncPlaylistBackedQueue(qint64 id)
{
    if (m_libraryReader->readsLocalCatalogue()) return;
    m_core->post([id](AppCore &core) {
        if (core.queueSession()->sourceKind() != QStringLiteral("playlist") || core.queueSession()->sourcePlaylistId() != id) return;
        QStringList paths;
        for (const auto &item : core.playlistDatabase()->items(id))
            if (!item.trackPath.isEmpty() && (item.status == PlaylistItemStatus::Matched || item.status == PlaylistItemStatus::Approximate)) paths.append(item.trackPath);
        auto tracks = playableTracks(core.database()->tracksForPaths(paths));
        const QVector<Track> liveQueue = core.player()->queue();
        const QString currentOccId = core.player()->currentOccurrenceId();
        // Preserve existing occurrence IDs in order for matching rows so
        // duplicate recordings keep distinct occurrences and active lookup
        // matches strictly by queueOccurrenceId.
        QHash<QString, QVector<QString>> liveOccByPath;
        for (const Track &lt : liveQueue) {
            if (!lt.queueOccurrenceId.isEmpty()) liveOccByPath[lt.path].push_back(lt.queueOccurrenceId);
        }
        QHash<QString, int> cursorByPath;
        int index = -1;
        for (int row = 0; row < tracks.size(); ++row) {
            auto it = liveOccByPath.constFind(tracks[row].path);
            if (it != liveOccByPath.cend()) {
                int &cursor = cursorByPath[tracks[row].path];
                if (cursor < it->size()) {
                    tracks[row].queueOccurrenceId = it->at(cursor++);
                }
            }
            if (!currentOccId.isEmpty() && tracks[row].queueOccurrenceId == currentOccId) {
                index = row;
            }
        }
        core.player()->resetQueue(tracks, index, -1, PlayerCore::QueueResetIntent::DerivedEdit);
        core.player()->prepareNext();
    });
}


void MainWindow::playAlbumNow(const QString &albumTitle)
{
    playAlbumsNow(albumTitle.isEmpty() ? QStringList() : QStringList{albumTitle});
}

void MainWindow::playAlbumsNow(const QStringList &albums)
{
    if (albums.isEmpty()) return;
    readArtistTracks(m_currentArtist, albums, [this](QVector<Track> tracks) {
        if (tracks.isEmpty()) return;
        m_core->post([tracks](AppCore &core) {
            const int start = static_cast<int>(core.player()->queue().size());
            core.player()->appendTracks(tracks);
            core.player()->playAt(start);
        });
    });
}


void MainWindow::playAlbumsReplacingQueue(const QStringList &albums)
{
    const quint64 intent = beginQueueReplaceIntent();
    const auto artist = m_currentArtist;
    readArtistTracks(artist, albums, [this, artist, albums, intent](QVector<Track> tracks) {
        if (intent != *m_queueReplaceRevision) return;
        const bool exact = !tracks.isEmpty() && tracks.first().localCatalogue;
        const QString displayArtist = exact ? tracks.first().albumArtistName : artist;
        const QString name = albums.size() == 1 ? QStringLiteral("%1 - %2").arg(displayArtist, exact ? tracks.first().albumTitle : albums.first())
            : QStringLiteral("%1 albums by %2").arg(albums.size()).arg(displayArtist);
        replaceQueueWithTracks(tracks, 0, QStringLiteral("album"), 0, name);
    });
}


void MainWindow::playArtistReplacingQueue(const QString &artist)
{
    const quint64 intent = beginQueueReplaceIntent();
    readArtistTracks(artist, {}, [this, artist, intent](QVector<Track> tracks) {
        if (intent != *m_queueReplaceRevision) return;
        const auto name = !tracks.isEmpty() && tracks.first().localCatalogue ? tracks.first().albumArtistName : artist;
        replaceQueueWithTracks(tracks, 0, QStringLiteral("artist"), 0, name);
    });
}


void MainWindow::addArtistToQueue(const QString &artist)
{
    readArtistTracks(artist, {}, [this](QVector<Track> tracks) { enqueueTracksFromMenu(tracks, QueueAddMode::Append, false); });
}


void MainWindow::startRadioFromAlbum(const QString &title)
{
    const quint64 intent = beginQueueReplaceIntent();
    readArtistTracks(m_currentArtist, {title}, [this, intent](QVector<Track> tracks) {
        if (intent != *m_queueReplaceRevision) return;
        if (!tracks.isEmpty()) startRadioFromSeed(tracks.first().path);
    });
}

void MainWindow::playNextAlbum(const QString &title)
{
    readArtistTracks(m_currentArtist, {title}, [this](QVector<Track> tracks) { enqueueTracksFromMenu(tracks, QueueAddMode::PlayNext, false); });
}


void MainWindow::addAlbumToQueue(const QString &title)
{
    readArtistTracks(m_currentArtist, {title}, [this](QVector<Track> tracks) { enqueueTracksFromMenu(tracks, QueueAddMode::Append, false); });
}


void MainWindow::playNextAlbumTemporary(const QString &title)
{
    readArtistTracks(m_currentArtist, {title}, [this](QVector<Track> tracks) { enqueueTracksFromMenu(tracks, QueueAddMode::PlayNext, true); });
}


void MainWindow::addAlbumToQueueTemporary(const QString &title)
{
    readArtistTracks(m_currentArtist, {title}, [this](QVector<Track> tracks) { enqueueTracksFromMenu(tracks, QueueAddMode::Append, true); });
}


void MainWindow::playQueueIndex(int index, bool notifyScrobbler, bool startPaused, bool explicitJump)
{
    m_player->playAt(m_queueStore->rowRef(index), notifyScrobbler, startPaused, explicitJump);
}


void MainWindow::playPreviousTrack()
{
    m_player->previous();
}

void MainWindow::playNextTrack()
{
    m_player->next();
}

void MainWindow::togglePlayback()
{
    m_player->togglePlayPause();
}

void MainWindow::playFromMpris()
{
    m_player->play();
}

void MainWindow::setVolumeFromMpris(double volume0To1)
{
    m_player->setVolume(volume0To1);
}

void MainWindow::applyPlayerVolume(double volume0To1)
{
    const int percent = std::clamp(static_cast<int>(std::lround(volume0To1 * 100.0)), 0, 100);
    if (m_playerBar != nullptr) {
        m_playerBar->setVolume(percent);
    }
    // AppCore handles MPRIS volume mirroring and state persistence.
}

void MainWindow::seekRelativeFromMpris(qint64 offsetMs)
{
    m_player->seekRelative(offsetMs);
}

void MainWindow::updatePlaybackPosition()
{
    const qint64 positionMs = std::max<qint64>(0, m_playback->position());
    const qint64 durationMs = m_playback->hasSource()
        ? std::max<qint64>(m_playback->duration(), m_player->currentTrack().durationMs)
        : std::max<qint64>(0, m_playback->duration());
    m_playerBar->setPosition(positionMs, durationMs);
    // AppCore handles MPRIS position/duration mirroring.
}

void MainWindow::updateCurrentAlbumArt(bool keepShown)
{
    const auto track = m_player->currentTrack();
    if (track.hasServiceSource()) {
        updateServiceAlbumArt();
        return;
    }
    m_serviceArtOccurrence.reset();
    m_serviceArtHandle = {};
    const auto generation = ++m_currentArtGeneration;
    if (!keepShown) onArtworkMissing(QStringLiteral("current"), generation);
    if (track.path.isEmpty()) return;
    readLibrary([track](LibraryReader::Stores &stores) {
        return PathResolver(stores.library.linkRoots()).resolveLocalPath(track.path, PathUse::Read).preferredPath;
    }, [this, track, generation](QString path) {
        if (generation != m_currentArtGeneration || !m_artworkCache) return;
        const QString directory = path.isEmpty() ? track.parentDir : QFileInfo(path).absolutePath();
        m_artworkCache->requestArtwork(QStringLiteral("current"), directory, path, nowPlayingArtSize(), generation);
    });
}

void MainWindow::updateServiceAlbumArt()
{
    const auto &snapshot = m_core->snapshot();
    if (!snapshot.currentTrack.hasServiceSource()) return;
    const auto &offer = snapshot.playbackArtwork;
    const auto &occurrence = snapshot.currentTrack.queueOccurrenceId;
    if (occurrence == m_serviceArtOccurrence && offer.handle == m_serviceArtHandle) return;
    m_serviceArtOccurrence = occurrence;
    m_serviceArtHandle = offer.handle;
    const auto generation = ++m_currentArtGeneration;
    onArtworkMissing(QStringLiteral("current"), generation);
    if (offer.handle.isNull()) return;
    if (offer.key && m_artworkCache)
        m_artworkCache->lookupExtensionRendition(offer.handle, generation, *offer.key);
    else
        sendServiceAlbumArt(offer.handle, generation);
}

void MainWindow::sendServiceAlbumArt(QUuid handle, quint64 generation, ArtworkImage cached)
{
    const auto &offer = m_core->snapshot().playbackArtwork;
    if (handle != m_serviceArtHandle || handle != offer.handle || generation != m_currentArtGeneration) return;
    std::optional<ExtensionArtwork::CachedRendition> rendition;
    if (!cached.isNull() && offer.key) {
        rendition.emplace(ExtensionArtwork::CachedRendition{*offer.key, cached.toRgba8888()});
    }
    m_core->requestPlaybackArtwork(handle, std::move(rendition));
}

StoreFile MainWindow::databasePath() const
{
    return m_core->environment().libraryPath;
}

static PlaylistItem playlistItemFromTrack(const Track &track, const QString &query)
{
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    PlaylistItem item;
    item.trackPath = track.path;
    item.titleSnapshot = display.title.isEmpty() ? track.filename : display.title;
    item.artistSnapshot = display.artistName.isEmpty() ? display.albumArtistName : display.artistName;
    item.albumSnapshot = display.albumTitle;
    item.durationMs = display.durationMs;
    item.query = query;
    item.status = track.missing ? PlaylistItemStatus::Missing : PlaylistItemStatus::Matched;
    item.fileRating0To100 = track.rating0To100;
    item.effectiveRating0To100 = track.effectiveRating0To100;
    if (track.localCatalogue) {
        item.recordingId = track.localCatalogue->recording;
        item.localCatalogue = track.localCatalogue;
    }
    if (track.localFile) {
        item.boundSourceId = track.localFile->id;
        item.localFile = track.localFile;
    } else {
        item.extensionListing = track.extensionListing;
    }
    return item;
}

static PlaylistItem corePlaylistItemFromTrack(const Track &track, const QString &query)
{
    auto item = playlistItemFromTrack(track, query);
    item.recordingId = track.localCatalogue ? track.localCatalogue->recording : QString();
    item.boundSourceId = track.localFile ? track.localFile->id : track.extensionListingId;
    item.addedAt = QDateTime::currentSecsSinceEpoch();
    return item;
}

void MainWindow::validatePlaylistTracks(const QVector<Track> &tracks, std::function<void(QVector<Track>)> done)
{
    if (std::ranges::any_of(tracks, [](const Track &track) {
        return !track.localFile && (track.path.isEmpty() || track.mpdCatalogue);
    })) {
        statusBar()->showMessage(QStringLiteral("Select playable library or extension tracks to edit playlists"), 5000);
        return;
    }

    QVector<qsizetype> localIndices;
    QVector<Track> localTracks;
    QVector<qsizetype> extIndices;
    QVector<Track> extTracks;
    for (qsizetype i = 0; i < tracks.size(); ++i) {
        if (tracks.at(i).hasServiceSource()) {
            extIndices.push_back(i);
            extTracks.push_back(tracks.at(i));
        } else {
            localIndices.push_back(i);
            localTracks.push_back(tracks.at(i));
        }
    }

    auto merged = std::make_shared<QVector<Track>>(tracks.size());
    auto finishLocal = [this, merged, localIndices, localTracks, done = std::move(done)]() mutable {
        if (localTracks.isEmpty()) {
            done(std::move(*merged));
            return;
        }
        validateCatalogueTracks(localTracks, [this, merged, localIndices, done = std::move(done)](QVector<Track> current) {
            if (current.size() != localIndices.size()
                || std::ranges::any_of(current, [](const Track &track) {
                    return !track.localFile || !track.localCatalogue || track.localCatalogue->recording.isEmpty();
                })) {
                statusBar()->showMessage(QStringLiteral("The selected files have no current Core recording"), 5000);
                return;
            }
            for (qsizetype i = 0; i < current.size(); ++i) {
                (*merged)[localIndices.at(i)] = std::move(current[i]);
            }
            done(std::move(*merged));
        }, true);
    };

    if (extTracks.isEmpty()) {
        finishLocal();
        return;
    }
    m_core->admitExtensionTracks(this, extTracks,
        [this, receiver = QPointer(this), merged, extIndices, finishLocal = std::move(finishLocal)]
        (AppCore::LocalFileAdmissionResult admitted) mutable {
            if (!receiver) return;
            if (!admitted.error.isEmpty() || admitted.items.size() != extIndices.size()) {
                statusBar()->showMessage(admitted.error.isEmpty()
                    ? QStringLiteral("Could not prepare extension tracks for playlist")
                    : admitted.error, 6000);
                return;
            }
            for (qsizetype i = 0; i < admitted.items.size(); ++i) {
                if (!admitted.items.at(i).track || !admitted.items.at(i).track->localCatalogue) {
                    statusBar()->showMessage(admitted.items.at(i).error.isEmpty()
                        ? QStringLiteral("Could not prepare extension track for playlist")
                        : admitted.items.at(i).error, 6000);
                    return;
                }
                (*merged)[extIndices.at(i)] = *admitted.items.at(i).track;
            }
            finishLocal();
        });
}

void MainWindow::openCorePlaylistModal(qint64 playlistId, qint64 itemId, const QString &query)
{
    using namespace muzaiten::domain;
    const auto playlist = m_playlistView ? m_playlistView->corePlaylistId(playlistId) : QString{};
    if (playlist.isEmpty()) return;
    auto *request = new QObject(this);
    m_libraryReader->corePlaylists(request, 1, playlist, true, [this, request, playlist, playlistId, itemId, query](auto result) {
        request->deleteLater();
        if (!result.ok()) { showStorageError(result.error.message); return; }
        if (result.value->playlists.isEmpty()) return;
        const auto &items = result.value->items.value(playlistId);
        const auto found = std::ranges::find(items, itemId, &PlaylistItem::id);
        if (itemId && found == items.end()) return;
        const PlaylistItem original = itemId ? *found : PlaylistItem{};
        auto *dialog = new PlaylistAddDialog(databasePath(), result.value->playlists.front().name, this,
            m_core->environment().localCatalogue);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->setRankConfig(Search::RankConfig::fromJsonString(m_librarySettings->setting(QStringLiteral("search.ranking"))));
        dialog->setEditMode(itemId > 0);
        auto added = std::make_shared<QHash<QString, std::pair<QString, QString>>>();
        auto recent = std::make_shared<QStringList>();
        auto paths = std::make_shared<QSet<QString>>();
        auto persistedPaths = std::make_shared<QSet<QString>>();
        for (const auto &item : items) if (!item.trackPath.isEmpty()) persistedPaths->insert(item.trackPath);
        *paths = *persistedPaths;
        dialog->setAddedPaths(*paths);
        if (itemId) {
            if (!original.candidatePaths.isEmpty()) {
                dialog->setOriginalCandidatePaths(original.candidatePaths);
                dialog->setQueryText(original.query);
            } else {
                dialog->setQueryText(query);
            }
            dialog->setEditContext(original.sourceText.isEmpty()
                ? QStringLiteral("Editing: %1 - %2").arg(original.artistSnapshot, original.titleSnapshot)
                : QStringLiteral("Imported as: %1").arg(original.sourceText));
        }
        const QPointer<PlaylistAddDialog> view(dialog);
        connect(dialog, &PlaylistAddDialog::itemChosen, dialog,
            [this, view, playlist, original, added, recent, paths](const Track &track, const QString &chosenQuery) {
                validatePlaylistTracks({track}, [this, view, playlist, original, added, recent, paths, chosenQuery](QVector<Track> current) {
                    auto item = corePlaylistItemFromTrack(current.front(), chosenQuery);
                    if (!original.occurrenceId.isEmpty()) {
                        item.coreBody = original.coreBody;
                        item.comment = original.comment;
                        item.sourceText = original.sourceText;
                        item.externalId = original.externalId;
                        item.addedAt = original.addedAt;
                        m_core->submitPlaylist(this, {UpdatePlaylistOccurrence{playlist.toStdString(),
                            original.occurrenceId.toStdString(),
                            LocalCatalogue::playlistInput(item, true, chosenQuery != original.query)}},
                            [this, occurrence = original.occurrenceId](QString editedPlaylist, QStringList, QString error) {
                                if (!error.isEmpty()) showStorageError(error);
                                else if (m_playlistView) m_playlistView->selectCoreOccurrence(editedPlaylist, occurrence);
                            });
                    } else {
                        m_core->submitPlaylist(this, {AppendPlaylistOccurrences{playlist.toStdString(), {LocalCatalogue::playlistInput(item)}}},
                            [this, view, added, recent, paths, path = item.trackPath, chosenQuery](QString, QStringList ids, QString error) {
                                if (!error.isEmpty()) { showStorageError(error); return; }
                                if (!view || ids.isEmpty()) return;
                                added->insert(ids.front(), {path, chosenQuery});
                                recent->push_back(ids.front());
                                paths->insert(path);
                                view->setAddedPaths(*paths);
                            });
                    }
                });
            });
        connect(dialog, &PlaylistAddDialog::undoRequested, dialog, [this, view, playlist, added, recent, paths, persistedPaths] {
            if (recent->isEmpty()) return;
            const auto occurrence = recent->takeLast();
            m_core->submitPlaylist(this, {RemovePlaylistOccurrences{playlist.toStdString(), {occurrence.toStdString()}}},
                [this, view, added, recent, paths, persistedPaths, occurrence](QString, QStringList, QString error) {
                    if (!error.isEmpty()) { recent->push_back(occurrence); showStorageError(error); return; }
                    const auto item = added->take(occurrence);
                    *paths = *persistedPaths;
                    for (const auto &remaining : *added) paths->insert(remaining.first);
                    if (view) { view->setAddedPaths(*paths); view->setQueryText(item.second); }
                });
        });
        dialog->open();
    });
}

void MainWindow::openPlaylistAddModal(qint64 playlistId)
{
    if (m_libraryReader->readsLocalCatalogue()) {
        openCorePlaylistModal(playlistId, 0, {});
        return;
    }
    if (playlistId <= 0) return;
    readLibrary([playlistId](LibraryReader::Stores &stores) {
        return std::make_pair(stores.playlists.playlist(playlistId), stores.playlists.items(playlistId));
    }, [this, playlistId](auto values) {
        auto *dialog = new PlaylistAddDialog(databasePath(), values.first.name, this, m_core->environment().localCatalogue);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->setRankConfig(Search::RankConfig::fromJsonString(m_librarySettings->setting(QStringLiteral("search.ranking"))));
        auto items = std::make_shared<QVector<PlaylistItem>>(std::move(values.second));
        auto addedIds = std::make_shared<QVector<qint64>>();
        const auto refresh = [dialog, items] {
            QSet<QString> paths;
            for (const auto &item : *items) if (!item.trackPath.isEmpty()) paths.insert(item.trackPath);
            dialog->setAddedPaths(paths);
        };
        refresh();
        connect(dialog, &PlaylistAddDialog::itemChosen, dialog, [this, dialog, playlistId, items, addedIds, refresh](const Track &track, const QString &query) {
            const auto item = playlistItemFromTrack(track, query);
            m_libraryWriter->appendPlaylistItems(dialog, 1, playlistId, {item}, [this, playlistId, items, addedIds, refresh, item](Async::Result<QVector<qint64>> result) mutable {
                if (!result.ok()) { showStorageError(result.error.message); return; }
                for (const auto id : *result.value) {
                    auto appended = item;
                    appended.id = id;
                    items->append(appended);
                    addedIds->append(id);
                }
                refresh();
                if (m_playlistView) m_playlistView->reloadPlaylists();
                syncPlaylistBackedQueue(playlistId);
            });
        });
        connect(dialog, &PlaylistAddDialog::undoRequested, dialog, [this, dialog, playlistId, items, addedIds, refresh] {
            if (addedIds->isEmpty()) return;
            const auto id = addedIds->takeLast();
            m_libraryWriter->write(dialog, 1, LibraryWriter::Store::Playlists, [id](LibraryWriter::Stores &stores, QString &error) {
                if (stores.playlists.removeItem(id)) return true;
                error = stores.playlists.lastError();
                return false;
            }, [this, dialog, playlistId, items, refresh, id](Async::Result<bool> result) {
                if (!result.ok()) { showStorageError(result.error.message); return; }
                for (auto it = items->begin(); it != items->end(); ++it) if (it->id == id) { dialog->setQueryText(it->query); items->erase(it); break; }
                refresh();
                if (m_playlistView) m_playlistView->reloadPlaylists();
                syncPlaylistBackedQueue(playlistId);
            });
        });
        dialog->open();
    });
}


void MainWindow::openPlaylistImportDialog(qint64 id)
{
    if (id <= 0) return;
    readLibrary([id](LibraryReader::Stores &stores) { return stores.playlists.playlist(id); }, [this, id](Playlist playlist) {
        PlaylistImportDialog dialog(databasePath(), playlist.name, this);
        if (dialog.exec() == QDialog::Accepted) commitImportResults(id, dialog);
    });
}


void MainWindow::commitImportResults(qint64 playlistId, const PlaylistImportDialog &dialog)
{
    commitImportItems(playlistId, dialog.results(), dialog.header(), dialog.resolvedPaths());
}

namespace {

// Fill a playlist item from a matcher outcome (the auto-resolved, no-triage path).
void fillItemFromOutcome(PlaylistItem &item, const PlaylistImportMatch &match)
{
    const QString fallbackComment =
        match.entry.comment.isEmpty() ? match.entry.rawLine : match.entry.comment;
    item.query = match.outcome.queryUsed;
    switch (match.outcome.decision) {
    case PlaylistMatcher::Decision::Matched: {
        const Search::SearchRecord &rec = match.outcome.best;
        item.trackPath = rec.path;
        item.titleSnapshot = rec.title;
        item.artistSnapshot = rec.artistName;
        item.albumSnapshot = rec.albumTitle;
        item.durationMs = rec.durationMs;
        item.status = PlaylistItemStatus::Matched;
        item.comment = match.entry.comment;  // matched rows keep only an explicit note
        break;
    }
    case PlaylistMatcher::Decision::Approximate: {
        // Auto-pick the best guess but flag it; keep the alternatives for re-pick.
        const Search::SearchRecord &rec = match.outcome.best;
        item.trackPath = rec.path;
        item.titleSnapshot = rec.title;
        item.artistSnapshot = rec.artistName;
        item.albumSnapshot = rec.albumTitle;
        item.durationMs = rec.durationMs;
        item.status = PlaylistItemStatus::Approximate;
        item.candidatePaths = match.outcome.candidatePaths;
        item.comment = fallbackComment;
        break;
    }
    case PlaylistMatcher::Decision::MultiMatch:
        item.titleSnapshot = match.entry.title;
        item.artistSnapshot = match.entry.artist;
        item.albumSnapshot = match.entry.album;
        item.durationMs = match.entry.durationMs;
        item.status = PlaylistItemStatus::MultiMatch;
        item.candidatePaths = match.outcome.candidatePaths;
        item.comment = fallbackComment;
        break;
    case PlaylistMatcher::Decision::Pending:
        item.titleSnapshot = match.entry.title;
        item.artistSnapshot = match.entry.artist;
        item.albumSnapshot = match.entry.album;
        item.durationMs = match.entry.durationMs;
        item.status = PlaylistItemStatus::Pending;
        item.comment = fallbackComment;
        break;
    }
}

// The immutable provenance fields (kept even after a row is matched/edited).
void applyImportProvenance(PlaylistItem &item, const PlaylistImportMatch &match)
{
    item.externalId = match.entry.externalId;
    item.addedAt = match.entry.addedAt;
    QString sourceText = match.entry.artist.isEmpty()
        ? match.entry.title
        : QStringLiteral("%1 - %2").arg(match.entry.artist, match.entry.title);
    if (sourceText.isEmpty()) {
        sourceText = match.entry.rawLine;
    }
    if (!match.entry.album.isEmpty() && !sourceText.isEmpty()) {
        sourceText += QStringLiteral(" — %1").arg(match.entry.album);
    }
    item.sourceText = sourceText;
}

} // namespace

void MainWindow::commitImportItems(qint64 playlistId, const QVector<PlaylistImportMatch> &matches,
                                   const PlaylistImport::ImportHeader &header, const QHash<int, QString> &resolved)
{
    auto counts = std::make_shared<std::pair<int, int>>(0, 0);
    writeLibrary(LibraryWriter::Store::Playlists, [playlistId, matches, header, resolved, counts](LibraryWriter::Stores &stores, QString &error) {
    const Playlist playlist = stores.playlists.playlist(playlistId);

    // Existing import source ids in this playlist → skip re-importing the same item.
    QSet<QString> seenExternalIds;
    const QVector<PlaylistItem> existingItems = stores.playlists.items(playlistId);
    for (const PlaylistItem &existing : existingItems) {
        if (!existing.externalId.isEmpty()) {
            seenExternalIds.insert(existing.externalId);
        }
    }

    // Honor a JSONL playlist header: name an as-yet-empty target and fill a blank
    // comment. Renaming a populated playlist would surprise the user, so guard on it.
    if (header.present) {
        if (existingItems.isEmpty() && !header.name.isEmpty() && header.name != playlist.name) {
            if (!stores.playlists.renamePlaylist(playlistId, header.name)) { error = stores.playlists.lastError(); return false; }
        }
        if (!header.comment.isEmpty() && playlist.comment.isEmpty()) {
            if (!stores.playlists.setPlaylistComment(playlistId, header.comment)) { error = stores.playlists.lastError(); return false; }
        }
    }

    int &added = counts->first;
    int &skipped = counts->second;
    QVector<PlaylistItem> items;
    for (int i = 0; i < matches.size(); ++i) {
        const PlaylistImportMatch &match = matches.at(i);
        const QString externalId = match.entry.externalId;
        if (!externalId.isEmpty() && seenExternalIds.contains(externalId)) {
            ++skipped;
            continue;
        }

        // Prefer an explicit (JSONL) comment; otherwise keep the raw source line on
        // unresolved rows so the user can see what failed to match.
        const QString fallbackComment =
            match.entry.comment.isEmpty() ? match.entry.rawLine : match.entry.comment;

        PlaylistItem item;
        // A triage pick in the preview resolves the row to a chosen candidate.
        bool resolvedByPick = false;
        const QString chosenPath = resolved.value(i);
        if (chosenPath == PlaylistImportDialog::noMatchMarker()) {
            // User rejected all candidates → land it empty (Pending), not MultiMatch.
            item.titleSnapshot = match.entry.title;
            item.artistSnapshot = match.entry.artist;
            item.albumSnapshot = match.entry.album;
            item.durationMs = match.entry.durationMs;
            item.status = PlaylistItemStatus::Pending;
            item.comment = fallbackComment;
            item.query = match.outcome.queryUsed;
            resolvedByPick = true;
        } else if (!chosenPath.isEmpty()) {
            const Track picked = stores.library.trackForPath(chosenPath);
            if (!picked.path.isEmpty()) {
                item = playlistItemFromTrack(picked, match.outcome.queryUsed);
                item.comment = fallbackComment;
                resolvedByPick = true;
            }
        }
        if (!resolvedByPick) {
            fillItemFromOutcome(item, match);
        }
        applyImportProvenance(item, match);
        items.push_back(item);
        {
            ++added;
            if (!externalId.isEmpty()) {
                seenExternalIds.insert(externalId);
            }
        }
    }
    if (!items.isEmpty() && stores.playlists.appendItems(playlistId, items).size() != items.size()) { error = stores.playlists.lastError(); return false; }
    return true;
    }, [this, playlistId, counts] {
        if (m_playlistView) m_playlistView->reloadPlaylists();
        syncPlaylistBackedQueue(playlistId);
        statusBar()->showMessage(QStringLiteral("Imported %1 items (%2 duplicates skipped)").arg(counts->first).arg(counts->second), 5000);
    });
}


void MainWindow::importAsNewPlaylist()
{
    PlaylistImportDialog dialog(databasePath(), QStringLiteral("new playlist"), this);
    if (dialog.exec() != QDialog::Accepted) return;
    const auto header = dialog.header();
    QString name = header.present ? header.name.trimmed() : QString{};
    if (name.isEmpty()) {
        bool ok = false;
        name = QInputDialog::getText(this, QStringLiteral("Import playlist"), QStringLiteral("Playlist name:"), QLineEdit::Normal,
            QStringLiteral("Imported playlist"), &ok).trimmed();
        if (!ok || name.isEmpty()) return;
    }
    const auto matches = dialog.results(); const auto resolved = dialog.resolvedPaths();
    auto id = std::make_shared<qint64>(0);
    writeLibrary(LibraryWriter::Store::Playlists, [name, header, id](LibraryWriter::Stores &stores, QString &error) {
        *id = stores.playlists.createPlaylist(name, header.comment);
        if (*id > 0) return true;
        error = stores.playlists.lastError();
        return false;
    }, [this, id, matches, resolved, header] { commitImportItems(*id, matches, header, resolved); });
}

void MainWindow::importDroppedFiles(const QStringList &paths)
{
    if (paths.isEmpty()) return;
    const bool running = !m_dropImportPlaylists.isEmpty();
    m_dropImportSelectNext = true;
    statusBar()->showMessage(running
        ? QStringLiteral("Queued %1 more playlist(s) onto the running import…").arg(paths.size())
        : QStringLiteral("Importing %1 playlist(s)… matching in the background (Esc to interrupt)").arg(paths.size()),
        0);
    switchMainView(MainView::Playlist);
    m_core->post([paths](AppCore &core) { core.importService()->importDroppedFiles(paths); });
}

void MainWindow::stopPlaylistImport(qint64 playlistId)
{
    m_core->post([playlistId](AppCore &core) { core.importService()->stopPlaylistImport(playlistId); });
}


void MainWindow::onDropImportPlaylistFinished(qint64 playlistId)
{
    m_dropImportPlaylists.remove(playlistId);
    if (m_playlistView != nullptr) {
        m_playlistView->setPlaylistImporting(playlistId, false);
        m_playlistView->refreshImportingPlaylist(playlistId);
    }
}

void MainWindow::cancelDropImport() { m_core->post([](AppCore &core) { core.importService()->cancelDrops(); }); }


void MainWindow::finishDropImport(bool interrupted, const QString &error)
{
    m_dropImportPlaylists.clear();
    m_dropImportSelectNext = false;
    if (m_playlistView) m_playlistView->setImportingPlaylists({});
    if (!error.isEmpty()) {
        statusBar()->showMessage(QStringLiteral("Could not finish importing playlists. %1. Any partial playlists were kept.").arg(error), 10000);
    } else {
        statusBar()->showMessage(interrupted
            ? QStringLiteral("Import interrupted, partial playlists kept.")
            : QStringLiteral("Import complete. Resolve multi/pending via the 'e' edit modal."),
            6000);
    }
}


void MainWindow::openPlaylistEditModal(qint64 playlistId, qint64 itemId, const QString &query)
{
    if (m_libraryReader->readsLocalCatalogue()) {
        openCorePlaylistModal(playlistId, itemId, query);
        return;
    }
    if (playlistId <= 0 || itemId <= 0) return;
    readLibrary([playlistId](LibraryReader::Stores &stores) {
        return std::make_pair(stores.playlists.playlist(playlistId), stores.playlists.items(playlistId));
    }, [this, playlistId, itemId, query](auto values) {
        auto *dialog = new PlaylistAddDialog(databasePath(), values.first.name, this, m_core->environment().localCatalogue);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->setRankConfig(Search::RankConfig::fromJsonString(m_librarySettings->setting(QStringLiteral("search.ranking"))));
        dialog->setEditMode(true);
        PlaylistItem original;
        QSet<QString> paths;
        for (const auto &item : values.second) {
            if (!item.trackPath.isEmpty()) paths.insert(item.trackPath);
            if (item.id == itemId) original = item;
        }
        dialog->setAddedPaths(paths); dialog->setQueryText(query); dialog->setPreferredPaths(original.candidatePaths);
        const QString shown = !original.sourceText.isEmpty() ? QStringLiteral("Imported as: %1").arg(original.sourceText)
            : QStringLiteral("Editing: %1 - %2").arg(original.artistSnapshot, original.titleSnapshot);
        dialog->setEditContext(shown);
        connect(dialog, &PlaylistAddDialog::itemChosen, dialog, [this, playlistId, itemId, original](const Track &track, const QString &chosenQuery) {
            auto item = playlistItemFromTrack(track, chosenQuery);
            item.id = itemId; item.playlistId = playlistId; item.comment = original.comment; item.sourceText = original.sourceText;
            item.externalId = original.externalId; item.addedAt = original.addedAt;
            writeLibrary(LibraryWriter::Store::Playlists, [item](LibraryWriter::Stores &stores, QString &error) {
                if (stores.playlists.updateItem(item)) return true;
                error = stores.playlists.lastError();
                return false;
            }, [this, playlistId, itemId] {
                if (m_playlistView) { m_playlistView->reloadPlaylists(); m_playlistView->selectItemById(itemId); }
                syncPlaylistBackedQueue(playlistId);
            });
        });
        dialog->open();
    });
}


void MainWindow::resolvePlaylistMultiMatches(qint64 playlistId)
{
    if (m_libraryReader->readsLocalCatalogue()) return;
    auto count = std::make_shared<qsizetype>(0);
    writeLibrary(LibraryWriter::Store::Library | LibraryWriter::Store::Playlists,
                 [playlistId, count](LibraryWriter::Stores &stores, QString &error) {
        QVector<PlaylistItem> updates;
        for (auto item : stores.playlists.items(playlistId)) {
            if (item.status != PlaylistItemStatus::MultiMatch) continue;
            const Track track = stores.library.trackForPath(item.candidatePaths.value(0));
            if (track.path.isEmpty()) continue;
            auto updated = playlistItemFromTrack(track, item.query);
            updated.id = item.id; updated.playlistId = playlistId; updated.status = PlaylistItemStatus::Approximate;
            updated.comment = item.comment; updated.sourceText = item.sourceText; updated.externalId = item.externalId;
            updated.addedAt = item.addedAt; updated.candidatePaths = item.candidatePaths;
            updates.append(updated);
        }
        for (const auto &item : updates) if (!stores.playlists.updateItem(item)) { error = stores.playlists.lastError(); return false; }
        *count = updates.size(); return true;
    }, [this, playlistId, count] {
        if (m_playlistView) m_playlistView->reloadPlaylists();
        syncPlaylistBackedQueue(playlistId);
        statusBar()->showMessage(QStringLiteral("Resolved %1 multi-matches to best guess (Approximate)").arg(*count), 6000);
    });
}


void MainWindow::openSemanticSearchDialog()
{
    if (m_semanticSearchDialog == nullptr) {
        m_semanticSearchDialog = new SemanticSearchDialog(m_libraryReader, m_core->environment().settingsPath,
            m_core->environment().featuresPath, this);
        connect(m_semanticSearchDialog, &SemanticSearchDialog::addToQueueRequested, this,
                [this](const QVector<Track> &tracks) {
                    enqueueTracksFromMenu(tracks, QueueAddMode::Append, false);
                });
        connect(m_semanticSearchDialog, &SemanticSearchDialog::playNextRequested, this,
                [this](const QVector<Track> &tracks) {
                    enqueueTracksFromMenu(tracks, QueueAddMode::PlayNext, false);
                });
        connect(m_semanticSearchDialog, &SemanticSearchDialog::playNowRequested, this,
                [this](const QVector<Track> &tracks) {
                    if (tracks.isEmpty()) return;
                    validateCatalogueTracks(tracks, [this](QVector<Track> current) {
                        if (current.isEmpty()) return;
                        m_core->post([current = std::move(current)](AppCore &core) {
                            const int start = static_cast<int>(core.player()->queue().size());
                            core.player()->appendTracks(current);
                            core.player()->playAt(start);
                        });
                    });
                });
        connect(m_semanticSearchDialog, &SemanticSearchDialog::statusMessageRequested, this,
                [this](const QString &message, int timeoutMs) {
                    statusBar()->showMessage(message, timeoutMs);
                });
    }
    m_semanticSearchDialog->show();
    m_semanticSearchDialog->raise();
    m_semanticSearchDialog->activateWindow();
    m_semanticSearchDialog->focusQuery();
}

void MainWindow::openAddToPlaylistDialog(const QVector<Track> &tracks)
{
    using namespace muzaiten::domain;
    if (m_libraryReader->readsLocalCatalogue()) {
        if (tracks.isEmpty()) return;
        auto *request = new QObject(this);
        m_libraryReader->corePlaylists(request, 1, {}, false, [this, request, tracks](auto result) {
            request->deleteLater();
            if (!result.ok()) { showStorageError(result.error.message); return; }
            const auto &playlists = result.value->playlists;
            QStringList names;
            for (const auto &playlist : playlists) names.push_back(playlist.name);
            bool accepted = false;
            const auto name = QInputDialog::getItem(this, QStringLiteral("Add to playlist"), QStringLiteral("Playlist:"),
                names, 0, true, &accepted).trimmed();
            if (!accepted || name.isEmpty()) return;
            const auto found = std::ranges::find(playlists, name, &Playlist::name);
            const auto existing = found != playlists.end() ? found->coreId : QString{};
            validatePlaylistTracks(tracks, [this, name, existing](QVector<Track> current) {
                std::vector<PlaylistOccurrenceInput> inputs;
                for (const auto &track : current)
                    inputs.push_back(LocalCatalogue::playlistInput(corePlaylistItemFromTrack(track, {})));
                const auto finish = [this](QString, QStringList, QString error) {
                    if (!error.isEmpty()) showStorageError(error);
                };
                if (existing.isEmpty()) {
                    m_core->submitPlaylist(this, {CreatePlaylist{name.toStdString(), {}, "manual", "private",
                        false, false, std::move(inputs)}}, finish);
                } else {
                    m_core->submitPlaylist(this, {AppendPlaylistOccurrences{existing.toStdString(), std::move(inputs)}}, finish);
                }
            });
        });
        return;
    }
    if (std::ranges::any_of(tracks, [](const Track &track) { return track.localFile || track.localCatalogue; })) {
        statusBar()->showMessage(QStringLiteral("Adding Core catalogue tracks to playlists requires the Core playlist service"), 5000);
        return;
    }
    if (tracks.isEmpty()) return;
    readLibrary([](LibraryReader::Stores &stores) { return stores.playlists.playlists(); }, [this, tracks](QVector<Playlist> playlists) {
        QStringList names;
        for (const auto &playlist : playlists) names.append(playlist.name);
        bool accepted = false;
        const QString name = QInputDialog::getItem(this, QStringLiteral("Add to playlist"), QStringLiteral("Playlist:"), names, 0, true, &accepted).trimmed();
        if (!accepted || name.isEmpty()) return;
        qint64 existing = 0;
        for (const auto &playlist : playlists) if (playlist.name == name) { existing = playlist.id; break; }
        auto id = std::make_shared<qint64>(existing);
        writeLibrary(LibraryWriter::Store::Playlists, [tracks, name, id](LibraryWriter::Stores &stores, QString &error) {
            if (*id <= 0) *id = stores.playlists.createPlaylist(name);
            if (*id <= 0) { error = stores.playlists.lastError(); return false; }
            QVector<PlaylistItem> items;
            for (const auto &track : tracks) items.append(playlistItemFromTrack(track, {}));
            if (stores.playlists.appendItems(*id, items).size() != items.size()) { error = stores.playlists.lastError(); return false; }
            return true;
        }, [this, id] {
            if (m_playlistView) m_playlistView->reloadPlaylists();
            syncPlaylistBackedQueue(*id);
        });
    });
}

void MainWindow::showLibraryReadError(QObject *request, const Async::Error &error)
{
    if (error.kind == Async::ErrorKind::Cancelled) {
        return;
    }
    if (request == m_artistRequests) {
        Async::recordDiagnostic(QStringLiteral("artists"), error);
        const bool sameScopeConfirmed = m_hasConfirmedArtists
            && m_confirmedArtistsSource == m_librarySource
            && m_artistSidebar->rowCount() > 0;
        m_artistSidebar->setLoadError(error, sameScopeConfirmed);
    } else if (request == m_albumRequests) {
        Async::recordDiagnostic(QStringLiteral("albums"), error);
        const bool sameScopeConfirmed = !m_currentArtist.isEmpty()
            && m_confirmedAlbumsArtist == m_currentArtist
            && m_confirmedAlbumsSource == m_librarySource
            && m_albumGrid->rowCount() > 0;
        m_albumFailureBanner->showError(error, sameScopeConfirmed);
        if (m_musicExplorerView != nullptr) {
            m_musicExplorerView->setAlbumLoadError(error, sameScopeConfirmed);
        }
    } else if (request == m_trackRequests) {
        Async::recordDiagnostic(QStringLiteral("tracks"), error);
        const bool sameScopeConfirmed = !m_currentArtist.isEmpty()
            && m_confirmedTracksArtist == m_currentArtist
            && m_confirmedTracksAlbumFilter == albumFilterKey(m_selectedAlbumTitles)
            && m_confirmedTracksSource == m_librarySource
            && m_trackTable->rowCount() > 0;
        m_trackFailureBanner->showError(error, sameScopeConfirmed);
    } else {
        Async::recordDiagnostic(QStringLiteral("library_read"), error);
    }
    showStorageError(error);
}

void MainWindow::showStorageError(const Async::Error &error)
{
    if (error.kind == Async::ErrorKind::Cancelled) {
        return;
    }
    statusBar()->showMessage(QStringLiteral("Storage: %1").arg(Async::formatErrorSummary(error)), 10000);
}

void MainWindow::showStorageError(const QString &message)
{
    const Async::Error classified = Async::classifyStorageMessage(message, QStringLiteral("storage"));
    Async::recordDiagnostic(QStringLiteral("storage"), classified);
    showStorageError(classified);
}

QString MainWindow::trackFlagKey(const Track &track) const
{
    return trackFlagCacheKey(track, m_core ? m_core->serviceRouting().get() : nullptr);
}

std::optional<bool> MainWindow::cachedTrackFlag(const Track &track, const QString &flag) const
{
    return cachedTrackFlag(trackFlagKey(track), flag);
}

std::optional<bool> MainWindow::cachedTrackFlag(const QString &path, const QString &flag) const
{
    const auto byPath = m_trackFlags.constFind(path);
    if (byPath == m_trackFlags.cend()) {
        return std::nullopt;
    }
    const auto byFlag = byPath->constFind(flag);
    if (byFlag == byPath->cend()) {
        return std::nullopt;
    }
    return *byFlag;
}

void MainWindow::loadTrackAnnotations(const QVector<Track> &tracks, QObject *context)
{
    if (!context) return;
    auto load = m_annotationLoads.find(context);
    if (load == m_annotationLoads.end()) {
        // A view's metadata reads and annotation reads have independent revisions.
        auto *receiver = new QObject(this);
        load = m_annotationLoads.insert(context, {receiver});
        connect(context, &QObject::destroyed, receiver, [this, context, receiver] {
            m_annotationLoads.remove(context);
            delete receiver;
        });
    }
    auto *receiver = load->receiver;
    const auto revision = ++load->revision;
    if (tracks.isEmpty()) {
        m_libraryReader->supersede(receiver, revision);
        if (context == m_queueAnnotationRequests) {
            m_pickReasons.clear();
            m_queueAnnotationError.reset();
            m_queueAnnotationErrorRefresh = false;
            m_rightSidebar->clearAnnotationLoadError();
            if (m_queueScreen != nullptr) {
                m_queueScreen->clearAnnotationLoadError();
            }
        } else if (context == m_searchView && m_searchView != nullptr) {
            m_searchView->clearAnnotationLoadError();
        }
        return;
    }
    const auto writeEpoch = m_flagWriteEpoch;
    QStringList requestedKeys;
    requestedKeys.reserve(tracks.size());
    for (const auto &track : tracks) {
        if (!track.path.isEmpty()) requestedKeys.push_back(trackFlagKey(track));
    }
    m_libraryReader->trackFlags(receiver, revision, tracks,
        [this, context, revision, writeEpoch, requestedKeys = std::move(requestedKeys)](auto result) {
            const auto current = m_annotationLoads.constFind(context);
            if (current == m_annotationLoads.cend() || current->revision != revision) {
                return;
            }
            if (result.status == Async::Status::Canceled || result.status == Async::Status::Superseded) {
                return;
            }
            if (!result.ok()) {
                Async::Error err = result.error;
                if (err.operation.isEmpty()) err.operation = QStringLiteral("track_flags");
                Async::recordDiagnostic(QStringLiteral("track_flags"), err);
                const bool hadConfirmed = std::ranges::any_of(requestedKeys, [this](const QString &key) {
                    return m_trackFlags.contains(key);
                });
                if (context == m_queueAnnotationRequests) {
                    m_queueAnnotationError = err;
                    m_queueAnnotationErrorRefresh = hadConfirmed;
                    m_rightSidebar->setAnnotationLoadError(err, hadConfirmed);
                    if (m_queueScreen != nullptr) {
                        m_queueScreen->setAnnotationLoadError(err, hadConfirmed);
                    }
                } else if (context == m_searchView && m_searchView != nullptr) {
                    m_searchView->setAnnotationLoadError(err, hadConfirmed);
                } else if (context == m_trackRequests && m_trackFailureBanner != nullptr) {
                    m_trackFailureBanner->showError(err, m_trackTable->rowCount() > 0);
                } else if (context == m_directoryRequests && m_libraryFileExplorer != nullptr) {
                    m_libraryFileExplorer->setLoadError(err, m_libraryFileExplorer->entryCount() > 0);
                }
                showStorageError(err);
                return;
            }
            if (context == m_queueAnnotationRequests) {
                m_queueAnnotationError.reset();
                m_queueAnnotationErrorRefresh = false;
                m_rightSidebar->clearAnnotationLoadError();
                if (m_queueScreen != nullptr) {
                    m_queueScreen->clearAnnotationLoadError();
                }
            } else if (context == m_searchView && m_searchView != nullptr) {
                m_searchView->clearAnnotationLoadError();
            }
            for (auto it = result.value->cbegin(); it != result.value->cend(); ++it) {
                const auto writes = m_trackFlagWrites.value(it.key());
                const auto merge = [&](const QString &flag, bool on) {
                    if (m_pendingFlagEdits.contains(qMakePair(it.key(), flag))) return;
                    if (writes.value(flag).committed <= writeEpoch) m_trackFlags[it.key()][flag] = on;
                };
                merge(QStringLiteral("never_radio"), it->neverRadio);
                merge(QStringLiteral("no_learn"), it->noLearn);
            }
        });

    if (context != m_queueAnnotationRequests) return;
    QSet<QString> paths;
    for (const auto &track : tracks)
        if (!track.path.isEmpty()) paths.insert(track.path);
    m_core->queryValue(receiver, [paths = std::move(paths)](AppCore &core) {
        return core.radioPickReasonsForPaths(paths);
    }, [this, context, revision](Async::Result<QHash<QString, QString>> result) {
        const auto current = m_annotationLoads.constFind(context);
        if (result.ok() && current != m_annotationLoads.cend() && current->revision == revision)
            m_pickReasons = std::move(*result.value);
    });
}

void MainWindow::loadTrackAnnotationsForPaths(const QStringList &paths, QObject *context)
{
    QVector<Track> tracks;
    tracks.reserve(paths.size());
    for (const auto &path : paths) tracks.emplaceBack().path = path;
    loadTrackAnnotations(tracks, context);
}
void MainWindow::validateCatalogueTracks(const QVector<Track> &tracks, std::function<void(QVector<Track>)> done,
    bool resolveSelectedRecordings)
{
    if (!m_libraryReader->readsLocalCatalogue()) {
        if (std::ranges::none_of(tracks, [](const Track &track) { return track.localFile || track.localCatalogue; })) {
            done(tracks);
        }
        return;
    }
    if (m_librarySourcesChanging) return;
    if (tracks.isEmpty()) {
        done(tracks);
        return;
    }

    QVector<qsizetype> coreIndices;
    QVector<Track> coreTracks;
    QVector<qsizetype> rawIndices;
    QStringList rawPaths;
    for (qsizetype i = 0; i < tracks.size(); ++i) {
        const Track &track = tracks.at(i);
        if (track.localFile || track.localCatalogue) {
            coreIndices.push_back(i);
            coreTracks.push_back(track);
        } else if (!track.hasServiceSource() && !track.mpdCatalogue) {
            rawIndices.push_back(i);
            rawPaths.push_back(track.path);
        }
    }
    if (coreTracks.isEmpty() && rawPaths.isEmpty()) {
        done(tracks);
        return;
    }

    struct State {
        QVector<Track> merged;
        int remaining = 0;
        bool failed = false;
        QString error;
        std::function<void(QVector<Track>)> done;
    };
    auto state = std::make_shared<State>();
    state->merged = tracks;
    state->remaining = (coreTracks.isEmpty() ? 0 : 1) + (rawPaths.isEmpty() ? 0 : 1);
    state->done = std::move(done);
    const auto epoch = m_catalogueEpoch;

    const auto settle = [this, epoch, state] {
        if (--state->remaining != 0) return;
        if (epoch != m_catalogueEpoch || m_librarySourcesChanging) return;
        if (state->failed) {
            statusBar()->showMessage(state->error.isEmpty()
                ? QStringLiteral("The selected Core catalogue files have changed") : state->error, 5000);
            return;
        }
        if (state->done) state->done(std::move(state->merged));
    };

    if (!coreTracks.isEmpty()) {
        auto *request = new QObject(this);
        m_libraryReader->localCatalogue(request, 1,
            {LibraryReader::CatalogueQuery::Page::Tracks, {}, {}, false, coreTracks,
             guessedPlaceholdersEnabled(), resolveSelectedRecordings},
            [this, request, epoch, state, coreIndices = std::move(coreIndices), settle](auto result) {
                request->deleteLater();
                if (epoch != m_catalogueEpoch || m_librarySourcesChanging) return;
                if (result.ok() && result.value->tracks.size() == coreIndices.size()) {
                    for (qsizetype i = 0; i < coreIndices.size(); ++i)
                        state->merged[coreIndices[i]] = std::move(result.value->tracks[i]);
                } else {
                    state->failed = true;
                }
                settle();
            });
    }

    if (!rawPaths.isEmpty()) {
        m_core->admitLocalFiles(this, std::move(rawPaths),
            [this, epoch, state, rawIndices = std::move(rawIndices), settle](AppCore::LocalFileAdmissionResult result) {
                if (epoch != m_catalogueEpoch || m_librarySourcesChanging) return;
                if (!result.error.isEmpty() || result.items.size() != rawIndices.size()) {
                    state->failed = true;
                    if (!result.error.isEmpty()) state->error = result.error;
                } else {
                    for (qsizetype i = 0; i < rawIndices.size(); ++i) {
                        if (!result.items[i].track) {
                            state->failed = true;
                            if (state->error.isEmpty() && !result.items[i].error.isEmpty())
                                state->error = result.items[i].error;
                            break;
                        }
                        state->merged[rawIndices[i]] = std::move(*result.items[i].track);
                    }
                }
                settle();
            });
    }
}

void MainWindow::readArtistTracks(const QString &artist, const QStringList &albums, std::function<void(QVector<Track>)> done)
{
    if (browsingLocalCatalogue()) {
        readLocalCatalogue(nullptr, {LibraryReader::CatalogueQuery::Page::Tracks, artist, albums, true},
            [done = std::move(done)](auto rows) { done(std::move(rows.tracks)); });
        return;
    }
    const auto source = m_librarySource;
    const auto musicDir = mpdMusicDirectory();
    const bool guessed = guessedPlaceholdersEnabled();
    readLibrary([artist, albums, source, musicDir, guessed](LibraryReader::Stores &stores) {
        stores.library.setGuessedPlaceholdersVisible(guessed);
        return source == LibrarySource::Mpd ? stores.mpdTracksForArtist(artist, musicDir, albums) : stores.library.tracksForArtist(artist, albums);
    }, [this, done = std::move(done)](QVector<Track> tracks) mutable { loadTrackAnnotations(tracks, m_bulkAnnotationRequests); done(std::move(tracks)); });
}

void MainWindow::writeLibrary(LibraryWriter::StoreMask stores,
                              std::function<bool(LibraryWriter::Stores &, QString &)> work, std::function<void()> done)
{
    auto *context = new QObject(this);
    m_libraryWriter->write(context, 1, stores, std::move(work), [this, context, done = std::move(done)](Async::Result<bool> result) {
        context->deleteLater();
        if (!result.ok() || !*result.value) { if (result.status == Async::Status::Failed) showStorageError(result.error); return; }
        if (done) done();
    });
}
