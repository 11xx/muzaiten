#include "ui/MainWindow.h"
#include "ui/SemanticStatusProcess.h"

#include <limits>

#include "Version.h"
#include "app/AppCore.h"
#include "app/AppPaths.h"
#include "core/MusicSort.h"
#include "core/Rating.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "fs/LinkRoot.h"
#include "playback/AudioDeviceControl.h"
#include "playback/DirectDeviceResolver.h"
#include "player/PlayerCore.h"
#include "playback/PlaybackBackend.h"
#include "playback/PlaybackProfileJson.h"
#include "mpd/MpdConfig.h"
#include "mpd/MpdImportWorker.h"
#include "ipc/IpcServer.h"
#include "mpris/MprisService.h"
#include "scanner/ArtworkCache.h"
#include "scanner/ArtworkSizing.h"
#include "ui/ArtworkCacheDialog.h"
#include "scanner/ScanPipeline.h"
#include "scanner/RatingTagSyncWorker.h"
#include "scrobble/LastFmCredentials.h"
#include "scrobble/LastFmScrobbler.h"
#include "scrobble/ListenBrainzHub.h"
#include "scrobble/ListenBrainzUrl.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ListenTracker.h"
#include "scrobble/ScrobbleBackfill.h"
#include "ui/AlbumGrid.h"
#include "ui/ArtistSidebar.h"
#include "ui/AudioAnalysisDialogs.h"
#include "ui/FileExplorerKeybindings.h"
#include "ui/FileExplorerView.h"
#include "ui/GenreCurationDialog.h"
#include "ui/IdleReleaseController.h"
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
#include "ui/PanelSearchController.h"
#include "ui/PlaybackProfileDialog.h"
#include "ui/PlaybackResumeDialog.h"
#include "ui/StopAfterDialog.h"
#include "ui/QueueKeybindings.h"
#include "ui/QueueScreen.h"
#include "ui/QueueStore.h"
#include "ui/RankingDialog.h"
#include "ui/RightSidebar.h"
#include "ui/PlaylistAddDialog.h"
#include "playlist/PlaylistDropImportWorker.h"
#include "ui/PlaylistImportDialog.h"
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

#include <QAction>
#include <QApplication>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QEvent>
#include <QEventLoop>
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
#include <QMessageBox>
#include <QCloseEvent>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QScopedValueRollback>
#include <QShortcut>
#include <QSet>
#include <QSpinBox>
#include <QSplitter>
#include <QStackedWidget>
#include <QStatusBar>
#include <QThread>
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

// Checks that an output device changed hands about once a second, reading
// PipeWire's graph without blocking the window, until the check holds or
// eleven checks have failed; either way |done| runs. It stops without running
// |done| as soon as |current| reports a newer output choice.
class DeviceOwnershipWait final : public QObject {
public:
    DeviceOwnershipWait(std::function<bool(const AudioDeviceControl::Snapshot &)> ready,
                        std::function<bool()> current, std::function<void()> done, QObject *parent)
        : QObject(parent)
        , m_ready(std::move(ready))
        , m_current(std::move(current))
        , m_done(std::move(done))
        , m_next(new QTimer(this))
    {
        m_next->setSingleShot(true);
        m_next->setInterval(1000);
        connect(m_next, &QTimer::timeout, this, &DeviceOwnershipWait::check);
    }

    void check()
    {
        if (!m_current()) {
            deleteLater();
            return;
        }
        AudioDeviceControl::readSnapshot(this, [this](const AudioDeviceControl::Snapshot &graph) {
            checked(graph);
        });
    }

private:
    void checked(const AudioDeviceControl::Snapshot &graph)
    {
        if (!m_current()) {
            deleteLater();
            return;
        }
        if (m_ready(graph) || --m_checksLeft <= 0) {
            deleteLater();
            m_done();
            return;
        }
        m_next->start();
    }

    std::function<bool(const AudioDeviceControl::Snapshot &)> m_ready;
    std::function<bool()> m_current;
    std::function<void()> m_done;
    QTimer *m_next = nullptr;
    int m_checksLeft = 11;
};

// Album titles are joined into one key string (for persistence and change
// detection) and split back. Use the ASCII Unit Separator (0x1F), which cannot
// occur in a real tag value, so a title that itself contains a newline still
// round-trips to a single filter entry instead of several bogus ones.
constexpr char16_t kAlbumFilterSeparator = u'\x1F';
constexpr int kRootSplitterMinimumTotal = 800;
constexpr int kCenterSplitterMinimumTotal = 300;
constexpr int kArtistSidebarMinimumWidth = 180;
constexpr int kCenterPaneMinimumWidth = 500;
constexpr int kRightSidebarMinimumWidth = 220;
constexpr int kPanelMinimumHeight = 140;
constexpr int kDefaultIdleReleaseSeconds = 60;
constexpr int kDefaultDeepReleaseSeconds = 300;
constexpr int kMaxMemoryReleaseSeconds = 3600;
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

QString mainAlbumGridStyleSheet(const QWidget *widget)
{
    return panelBorderStyleSheet(
        QStringLiteral("AlbumGrid#MainAlbumGrid"),
        panelNoBorders(),
        widget);
}

void setStyleSheetIfChanged(QWidget *widget, const QString &style)
{
    if (widget != nullptr && widget->styleSheet() != style) {
        widget->setStyleSheet(style);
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

void trimQueueBacklog(QJsonArray *backlog, int limit)
{
    if (backlog == nullptr || limit <= 0) {
        return;
    }
    while (backlog->size() > limit) {
        backlog->removeLast();
    }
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

bool removeQueueSnapshotFromArray(QJsonArray *array, const QString &keyOrId)
{
    if (array == nullptr || keyOrId.isEmpty()) {
        return false;
    }
    for (qsizetype i = 0; i < array->size(); ++i) {
        const QJsonObject snapshot = array->at(i).toObject();
        if (queueSnapshotKey(snapshot) == keyOrId || snapshot.value(QStringLiteral("id")).toString() == keyOrId) {
            array->removeAt(i);
            return true;
        }
    }
    return false;
}

bool removeQueueSnapshotFromRoot(QJsonObject *root, const QString &keyOrId)
{
    if (root == nullptr || keyOrId.isEmpty()) {
        return false;
    }
    QJsonArray backlog = queueBacklogFromRoot(*root);
    QJsonArray radioBacklog = radioQueueBacklogFromRoot(*root);
    const bool removedFromBacklog = removeQueueSnapshotFromArray(&backlog, keyOrId);
    const bool removedFromRadioBacklog = removeQueueSnapshotFromArray(&radioBacklog, keyOrId);
    const bool removedAutomatic = removedFromBacklog || removedFromRadioBacklog;
    if (removedAutomatic) {
        root->remove(QStringLiteral("previous"));
        root->insert(QStringLiteral("backlog"), backlog);
        root->insert(QStringLiteral("radioBacklog"), radioBacklog);
        return true;
    }
    QJsonArray saved = root->value(QStringLiteral("saved")).toArray();
    if (removeQueueSnapshotFromArray(&saved, keyOrId)) {
        root->insert(QStringLiteral("saved"), saved);
        return true;
    }
    const QJsonObject previous = root->value(QStringLiteral("previous")).toObject();
    if (queueSnapshotKey(previous) == keyOrId || previous.value(QStringLiteral("id")).toString() == keyOrId) {
        root->remove(QStringLiteral("previous"));
        return true;
    }
    return false;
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

// Heuristic: does a GStreamer error string read like "the output device is
// busy / can't be opened"? Those are the failures a takeover can fix; other
// errors (decode, file-not-found) must not flash a takeover button.
bool deviceErrorLooksLikeBusy(const QString &error)
{
    static const char *const kBusyMarkers[] = {
        "internal data stream",
        "could not open audio device",
        "device is being used",
        "resource busy",
        "device or resource busy",
        "failed to open",
    };
    const QString lower = error.toLower();
    for (const char *marker : kBusyMarkers) {
        if (lower.contains(QLatin1String(marker)))
            return true;
    }
    return false;
}



QString playbackStateName(PlaybackBackend::State state)
{
    switch (state) {
    case PlaybackBackend::State::Playing:
        return QStringLiteral("playing");
    case PlaybackBackend::State::Paused:
        return QStringLiteral("paused");
    case PlaybackBackend::State::Buffering:
        return QStringLiteral("buffering");
    case PlaybackBackend::State::Error:
        return QStringLiteral("error");
    case PlaybackBackend::State::Stopped:
        break;
    }
    return QStringLiteral("stopped");
}


Track trackFromJson(const QJsonObject &root)
{
    Track track;
    track.path = root.value(QStringLiteral("path")).toString();
    track.parentDir = root.value(QStringLiteral("parentDir")).toString();
    track.filename = root.value(QStringLiteral("filename")).toString(QFileInfo(track.path).fileName());
    track.title = root.value(QStringLiteral("title")).toString();
    track.artistName = root.value(QStringLiteral("artistName")).toString();
    track.albumArtistName = root.value(QStringLiteral("albumArtistName")).toString();
    track.albumTitle = root.value(QStringLiteral("albumTitle")).toString();
    track.date = root.value(QStringLiteral("date")).toString();
    track.originalDate = root.value(QStringLiteral("originalDate")).toString();
    track.trackNumber = root.value(QStringLiteral("trackNumber")).toInt();
    track.discNumber = root.value(QStringLiteral("discNumber")).toInt();
    track.durationMs = root.value(QStringLiteral("durationMs")).toString().toLongLong();
    track.rating0To100 = root.value(QStringLiteral("rating0To100")).toInt(Rating::unset);
    track.effectiveRating0To100 = root.value(QStringLiteral("effectiveRating0To100")).toInt(track.rating0To100);
    track.hasUserRating = root.value(QStringLiteral("hasUserRating")).toBool();
    track.fileSize = root.value(QStringLiteral("fileSize")).toString().toLongLong();
    track.missing = root.value(QStringLiteral("missing")).toBool(false);
    track.codec = root.value(QStringLiteral("codec")).toString();
    // Snapshots written before codec was persisted (and any other gap) fall back
    // to the lower-cased file extension, which is exactly what the scanner stores
    // — so DSD detection recovers immediately even for an old saved queue.
    if (track.codec.isEmpty()) {
        track.codec = QFileInfo(track.path).suffix().toLower();
    }
    track.sampleRateHz = root.value(QStringLiteral("sampleRateHz")).toInt();
    track.bitrateKbps = root.value(QStringLiteral("bitrateKbps")).toInt();
    track.channels = root.value(QStringLiteral("channels")).toInt();
    track.bitDepth = root.value(QStringLiteral("bitDepth")).toInt();
    return track;
}

QString cleanDirectoryPath(const QString &path)
{
    const QString cleaned = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
    if (cleaned.size() > 1 && cleaned.endsWith(QLatin1Char('/'))) {
        return cleaned.left(cleaned.size() - 1);
    }
    return cleaned;
}



} // namespace

static PlaylistItem playlistItemFromTrack(const Track &track, const QString &query);

MainWindow::MainWindow(AppCore *core, QWidget *parent)
    : QMainWindow(parent)
    , m_core(core)
{
    m_player    = m_core->player();
    m_playback  = m_core->backend();
    m_database  = m_core->database();
    m_playlistDb= m_core->playlistDatabase();
    m_state     = m_core->settings();
    m_artworkCache = m_core->artworkCache();
    m_listenHistory= m_core->listenHistory();
    m_listenTracker= m_core->listenTracker();
    m_mpris     = m_core->mpris();
    m_ipc       = m_core->ipc();
    m_listenBrainzHub = m_core->listenBrainzHub();
    m_lastFmScrobbler       = m_core->lastFmScrobbler();
    m_scanController = new ScanController(*this);
    m_ratingSyncController = new RatingSyncController(*this);
    m_viewStatePersistence = new ViewStatePersistence(*this);
    m_queueSnapshotStore = m_core->queueSession();
    setWindowTitle(QStringLiteral("muzaiten"));
    qRegisterMetaType<RatingTagSyncSummary>("RatingTagSyncSummary");
    resize(1440, 900);
    setMinimumSize(1100, 700);

    auto *central = new QWidget(this);
    auto *centralLayout = new QVBoxLayout(central);
    centralLayout->setContentsMargins(0, 0, 0, 0);
    centralLayout->setSpacing(0);

    m_playerBar = new PlayerBar(central);
    centralLayout->addWidget(m_playerBar, 0);

    m_mainStack = new QStackedWidget(central);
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
    m_albumGrid = new AlbumGrid(m_centerSplitter);
    m_albumGrid->setObjectName(QStringLiteral("MainAlbumGrid"));
    m_albumGrid->setMinimumHeight(kPanelMinimumHeight);
    m_trackTable = new TrackTable(m_centerSplitter);
    m_trackTable->setMinimumHeight(kPanelMinimumHeight);
    m_trackTable->setTrackFlagResolver([this](const Track &track, const QString &flag) {
        return m_core->trackFlag(track.path, flag);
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
        return m_core->radioPickReason(path);
    });
    m_rightSidebar->setTrackFlagResolver([this](const Track &track, const QString &flag) {
        return m_core->trackFlag(track.path, flag);
    });

    m_rootSplitter->addWidget(m_artistSidebar);
    m_rootSplitter->addWidget(m_libraryCenterStack);
    m_rootSplitter->addWidget(m_rightSidebar);
    m_rootSplitter->setStretchFactor(0, 0);
    m_rootSplitter->setStretchFactor(1, 1);
    m_rootSplitter->setStretchFactor(2, 0);
    m_rootSplitter->setSizes({197, 1296, 298});
    restylePanelBorders();

    // The library home stays constructed (it's the default view), but its decoded
    // cover thumbnails are the single biggest heap consumer. Drop them once the
    // user has been on another screen past the idle window, and re-stream them
    // when they return.
    new IdleReleaseController(m_rootSplitter,
                             [this] { m_albumGrid->releaseArtwork(); },
                             [this] { m_albumGrid->reloadArtwork(); },
                             idleReleaseMs());
    // A longer second tier asks SQLite to drop retained artwork-cache pages too.
    // Returning to the library can still re-stream covers, but a long stay on a
    // different screen reclaims more memory than dropping per-cell QIcons alone.
    new IdleReleaseController(m_rootSplitter,
                             [this] {
                                 QMetaObject::invokeMethod(m_artworkCache, "releaseCacheMemory", Qt::QueuedConnection);
                             },
                             {},
                             deepReleaseMs());

    m_panelSearch = new PanelSearchController(central);

    m_mainStack->addWidget(m_rootSplitter);

    centralLayout->addWidget(m_mainStack, 1);
    centralLayout->addWidget(m_panelSearch, 0);
    setCentralWidget(central);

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
    connect(m_core, &AppCore::radioLoadingChanged, m_radioProgress, &QWidget::setVisible);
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
    m_outputIndicator = new QLabel(this);
    m_outputIndicator->setVisible(false);
    statusBar()->addPermanentWidget(m_outputIndicator);

    m_directDevices = m_core->directDevices();
    connect(m_takeOverDeviceButton, &QPushButton::clicked, this, [this]() {
        if (m_dsdTakeoverPromptActive) {
            resolveDsdTakeoverPrompt(/*accepted=*/true);
        } else {
            attemptDeviceTakeover();
        }
    });
    m_dsdTakeoverPromptTimer = new QTimer(this);
    m_dsdTakeoverPromptTimer->setInterval(1000);
    connect(m_dsdTakeoverPromptTimer, &QTimer::timeout, this, [this]() {
        --m_dsdTakeoverSecondsRemaining;
        if (m_dsdTakeoverSecondsRemaining <= 0) {
            resolveDsdTakeoverPrompt(/*accepted=*/false);
        } else {
            updateDsdTakeoverPromptText();
        }
    });
    m_takenOverDsdReleaseTimer = new QTimer(this);
    m_takenOverDsdReleaseTimer->setSingleShot(true);
    connect(m_takenOverDsdReleaseTimer, &QTimer::timeout, this, &MainWindow::releaseHeldOutputDevice);

    // AppCore owns playback, the queue session and data stores. The window
    // borrows them and keeps only the views and interactive prompts.
    connect(m_queueSnapshotStore, &QueueSnapshotStore::sourceChanged, this, &MainWindow::refreshQueueSourceDependentUi);
    connect(m_queueSnapshotStore, &QueueSnapshotStore::snapshotsChanged, this, &MainWindow::refreshSavedQueuePlaylistEntries);
    connect(m_queueSnapshotStore, &QueueSnapshotStore::playlistItemsChanged, this, [this]() {
        if (m_playlistView != nullptr) {
            m_playlistView->reloadItems();
            m_playlistView->reloadPlaylists();
        }
    });
    connect(m_player, &PlayerCore::queueChanged, this, &MainWindow::syncQueueState);
    connect(m_player, &PlayerCore::queueTracksChanged, this, &MainWindow::patchQueueRows);
    connect(m_player, &PlayerCore::currentIndexChanged, this, &MainWindow::onPlayerIndexChanged);
    connect(m_player, &PlayerCore::playNextRangeChanged, this, &MainWindow::refreshPlayNextRange);
    connect(m_player, &PlayerCore::currentTrackChanged, this, &MainWindow::presentTrack);
    connect(m_player, &PlayerCore::currentTrackChanged, this, [this](const Track &track, bool) {
        // Selecting a different playable track invalidates a still-visible DSD
        // question. PlayerCore has already discarded its pending request; this
        // only tears down the stale status-bar affordance.
        if (m_dsdTakeoverPromptActive) {
            m_dsdTakeoverPromptTimer->stop();
            m_dsdTakeoverPromptActive = false;
            m_pendingDsdTakeoverDevice.clear();
            m_takeOverDeviceButton->setVisible(false);
            m_takeOverDeviceButton->setText(QStringLiteral("Take over device"));
        }
        releaseDsdDeviceForPcmTrack(track);
    });
    connect(m_player, &PlayerCore::stopAfterChanged, this, [this]() {
        m_playerBar->setStopAfterStatus(m_player->stopAfterStatus());
    });
    connect(m_player, &PlayerCore::stopAfterTriggered, this, [this]() {
        ++m_stopAfterTriggerGeneration;
    });
    connect(m_player, &PlayerCore::currentTrackUpdated, this, &MainWindow::presentCurrentTrackUpdate);
    connect(m_player, &PlayerCore::playbackCleared, this, &MainWindow::clearPresentedTrack);
    connect(m_player, &PlayerCore::volumeChanged, this, &MainWindow::applyPlayerVolume);
    // PlayerCore is the source of truth: reflect mode changes on the player bar.
    // AppCore handles MPRIS mirroring and state persistence independently.
    connect(m_player, &PlayerCore::repeatModeChanged, this, [this](RepeatMode mode) {
        m_playerBar->setRepeatMode(mode);
    });
    connect(m_player, &PlayerCore::shuffleModeChanged, this, [this](ShuffleMode mode) {
        m_playerBar->setShuffleMode(mode);
    });
    connect(m_player, &PlayerCore::radioActiveChanged, this, [this]() { syncRadioUiState(); });
    // Shuffle-percent persistence is handled by AppCore (state + MPRIS).
    connect(m_player, &PlayerCore::trackUnresolvable, this, [this](const Track &track) {
        QMessageBox::warning(this, QStringLiteral("Playback"),
                             QStringLiteral("Could not resolve a readable file for %1").arg(track.path));
    });
    connect(m_player, &PlayerCore::dsdTakeoverRequested, this, &MainWindow::showDsdTakeoverPrompt);
    connect(m_player, &PlayerCore::trackStartSkipped, this, [this](const Track &track, const QString &reason) {
        const QString title = track.title.isEmpty() ? track.filename : track.title;
        statusBar()->showMessage(reason.isEmpty()
                                     ? QStringLiteral("Skipped %1").arg(title)
                                     : QStringLiteral("Skipped %1: %2").arg(title, reason),
                                 8000);
    });
    m_playbackStateSaveTimer = new QTimer(this);
    m_playbackStateSaveTimer->setSingleShot(true);
    m_playbackStateSaveTimer->setInterval(2000);
    connect(m_playbackStateSaveTimer, &QTimer::timeout, this, [this]() {
        savePlaybackState();
    });

    // The sidebar enriches queue tracks from the library database.
    if (m_rightSidebar) {
        m_rightSidebar->setDatabase(m_database);
    }

    connect(m_artworkCache, &ArtworkCache::artworkReady, this, &MainWindow::onArtworkReady);
    connect(m_artworkCache, &ArtworkCache::artworkMissing, this, &MainWindow::onArtworkMissing);
    connect(m_artworkCache, &ArtworkCache::usageChanged, this, [this](const ArtworkCacheUsage &usage) {
        m_artworkUsage = usage;
    });
    m_artworkBudgetTimer = new QTimer(this);
    m_artworkBudgetTimer->setSingleShot(true);
    m_artworkBudgetTimer->setInterval(1000);
    connect(m_artworkBudgetTimer, &QTimer::timeout, this, &MainWindow::pushArtworkBudgetInputs);

    // scrobbler signal connections TO the UI (statusBar, QMessageBox).
    // The workers and threads themselves are owned by AppCore.
    connect(m_listenBrainzHub, &ListenBrainzHub::submissionFailed, this,
            [this](const QString &, const QString &message) { statusBar()->showMessage(message, 10000); });
    connect(m_listenBrainzHub, &ListenBrainzHub::backlogProcessed, this,
            [this](const QString &destinationId, int sent, int skipped, int remaining) {
                statusBar()->showMessage(QStringLiteral("%1 processed %2 listens (%3 skipped, %4 pending)")
                                             .arg(scrobbleDestinationName(destinationId))
                                             .arg(sent)
                                             .arg(skipped)
                                             .arg(remaining),
                                         6000);
                updateScrobbleBacklogActions();
            });
    connect(m_listenBrainzHub, &ListenBrainzHub::disabledAfterFailures, this,
            [this](const QString &destinationId, const QString &message) {
                // Only the destination that failed is turned off; the others
                // keep scrobbling.
                setScrobbleDestinationEnabled(destinationId, false);
                configureListenBrainz();
                statusBar()->showMessage(message, 15000);
                QMessageBox::warning(this, scrobbleDestinationName(destinationId), message);
            });
    connect(m_listenBrainzHub, &ListenBrainzHub::tokenValidated, this,
            [this](const QString &destinationId, quint64, const ScrobbleTestResult &result) {
                // While the panel is open it reports each result on the row it
                // belongs to, and it alone knows which replies are still
                // current. Announcing them here as well would put a superseded
                // one in the status bar.
                if (m_openScrobblersPanel != nullptr) {
                    return;
                }
                const QString name = scrobbleDestinationName(destinationId);
                QString message;
                switch (result.outcome) {
                case ScrobbleTestResult::Outcome::Accepted:
                    message = QStringLiteral("%1 token valid: connected as %2").arg(name, result.userName);
                    break;
                case ScrobbleTestResult::Outcome::Rejected:
                    message = QStringLiteral("%1 token is invalid.").arg(name);
                    break;
                case ScrobbleTestResult::Outcome::Unanswered:
                    message = QStringLiteral("%1 did not answer, so its token was not checked. %2")
                                  .arg(name, result.error);
                    break;
                }
                statusBar()->showMessage(message, 8000);
            });

    connect(m_lastFmScrobbler, &LastFmScrobbler::submissionFailed, this, [this](const QString &message) {
        statusBar()->showMessage(message, 10000);
    });
    connect(m_lastFmScrobbler, &LastFmScrobbler::backlogProcessed, this, [this](int sent, int skipped, int remaining) {
        statusBar()->showMessage(QStringLiteral("Last.fm processed %1 scrobbles (%2 skipped, %3 pending)")
                                     .arg(sent)
                                     .arg(skipped)
                                     .arg(remaining),
                                 6000);
        updateScrobbleBacklogActions();
    });
    connect(m_lastFmScrobbler, &LastFmScrobbler::disabledAfterFailures, this, [this](const QString &message) {
        setScrobbleDestinationEnabled(ScrobbleDestinationConfig::lastFmId(), false);
        configureLastFm();
        statusBar()->showMessage(message, 15000);
        QMessageBox::warning(this, QStringLiteral("Last.fm"), message);
    });
    connect(m_lastFmScrobbler, &LastFmScrobbler::authenticationUrlReady, this, [this](const QUrl &url) {
        QDesktopServices::openUrl(url);
        statusBar()->showMessage(QStringLiteral("Authorize muzaiten in your browser; it will connect automatically."), 15000);
    });
    connect(m_lastFmScrobbler, &LastFmScrobbler::authenticationSucceeded, this, [this](const QString &username, const QString &sessionKey) {
        m_database->setSetting(QStringLiteral("lastfm.username"), username);
        m_database->setSetting(QStringLiteral("lastfm.sessionKey"), sessionKey);
        setScrobbleDestinationEnabled(ScrobbleDestinationConfig::lastFmId(), true);
        configureLastFm();
        statusBar()->showMessage(username.isEmpty() ? QStringLiteral("Last.fm authentication complete")
                                                    : QStringLiteral("Last.fm authenticated as %1").arg(username),
                                 8000);
    });
    connect(m_lastFmScrobbler, &LastFmScrobbler::authenticationFailed, this, [this](const QString &message) {
        statusBar()->showMessage(message, 10000);
        QMessageBox::warning(this, QStringLiteral("Last.fm"), message);
    });

    connect(m_artistSidebar, &ArtistSidebar::artistSelected, this, &MainWindow::selectArtist);
    connect(m_artistSidebar, &ArtistSidebar::artistPlayRequested, this, &MainWindow::playArtistReplacingQueue);
    connect(m_artistSidebar, &ArtistSidebar::artistAddToQueueRequested, this, &MainWindow::addArtistToQueue);
    connect(m_artistSidebar, &ArtistSidebar::startArtistRadioRequested,
            this, &MainWindow::startArtistRadio);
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
        QVector<Track> tracks;
        for (const QString &title : titles) {
            const QVector<Track> albumTracks = m_librarySource == LibrarySource::Mpd
                ? m_database->mpdTracksForArtist(m_currentArtist, mpdMusicDirectory(), title)
                : m_database->tracksForArtist(m_currentArtist, title);
            tracks.append(albumTracks);
        }
        openAddToPlaylistDialog(tracks);
    });
    connect(m_albumGrid, &AlbumGrid::albumRatingChanged, this, &MainWindow::applyAlbumRating);
    connect(m_albumGrid, &AlbumGrid::viewSettingsChanged, this, &MainWindow::saveAlbumGridViewSettings);
    connect(m_artistSidebar, &ArtistSidebar::viewSettingsChanged, this, &MainWindow::saveArtistSidebarViewSettings);
    connect(m_rightSidebar, &RightSidebar::viewSettingsChanged, this, &MainWindow::saveRightSidebarViewSettings);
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
            this, [this](int row) { m_core->refreshRadioPicksBelow(row); });
    // MPRIS transport, IPC, and tray are handled by AppCore.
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
        if (value != previous && m_audioAnalysisProcess != nullptr) {
            m_audioAnalysisRestartPending = true;
            statusBar()->showMessage(QStringLiteral("Applying %1 analysis power, restarting analysis...").arg(value), 6000);
            cancelAudioAnalysis();
        }
    });
    m_playerBar->setAnalysisPower(analysisPowerSetting());
    m_database->setGuessedPlaceholdersVisible(guessedPlaceholdersEnabled());
    m_playerBar->setShowGuessedPlaceholders(guessedPlaceholdersEnabled());
    connect(m_playerBar, &PlayerBar::showGuessedPlaceholdersChanged, this, [this](bool show) {
        m_state->setSetting(QStringLiteral("scan.guessedPlaceholders"), show ? QStringLiteral("1") : QStringLiteral("0"));
        m_database->setGuessedPlaceholdersVisible(show);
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
    connect(m_playerBar, &PlayerBar::playbackProfileRequested, this, &MainWindow::configurePlaybackProfile);
    connect(m_playerBar, &PlayerBar::playbackResumeRequested, this, &MainWindow::configurePlaybackResume);
    connect(m_playerBar, &PlayerBar::releaseDeviceRequested, this, &MainWindow::releaseHeldOutputDevice);
    connect(m_playerBar, &PlayerBar::stopAfterMinutesRequested,
            m_player, &PlayerCore::armStopAfterMinutes);
    connect(m_playerBar, &PlayerBar::stopAfterCompletionsRequested,
            m_player, &PlayerCore::armStopAfterCompletions);
    connect(m_playerBar, &PlayerBar::stopAfterCancelRequested,
            m_player, &PlayerCore::cancelStopAfter);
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
        TasteProfileDialog dialog(this);
        connect(&dialog, &TasteProfileDialog::startRequested, this, [this](const QString &name) {
            const QString unavailable = QStringLiteral("Taste radio: seed or candidate pool is unavailable");
            AppCore::RadioStartHooks hooks;
            hooks.finished = [window = QPointer<MainWindow>(this), unavailable](AppCore::RadioStartOutcome outcome) {
                if (window && outcome == AppCore::RadioStartOutcome::Unavailable) {
                    window->statusBar()->showMessage(unavailable, 4000);
                }
            };
            switch (m_core->startTasteRadio(name, hooks)) {
            case AppCore::TasteRadioStart::Started:
                break;
            case AppCore::TasteRadioStart::TooLarge:
                statusBar()->showMessage(
                    QStringLiteral("Taste radio: this seed exceeds 64 KiB once your genre aliases are applied"), 6000);
                break;
            case AppCore::TasteRadioStart::Unavailable:
                statusBar()->showMessage(unavailable, 4000);
                break;
            }
        });
        connect(&dialog, &TasteProfileDialog::stopRequested, m_core, &AppCore::stopRadio);
        connect(&dialog, &TasteProfileDialog::removed, this, [this](const QString &name) {
            if (m_core->activeTasteSeedName() == name) {
                m_core->stopRadio();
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
        const QString result = m_core->startBackfill(service);
        QString message;
        if (result == QLatin1String("already-running")) {
            message = QStringLiteral("A scrobble backfill is already running");
        } else if (result == QLatin1String("missing-credentials")) {
            message = service == QLatin1String("listenbrainz")
                ? QStringLiteral("Set a ListenBrainz token first")
                : QStringLiteral("Set Last.fm credentials first");
        } else if (result == QLatin1String("unknown-service")) {
            message = QStringLiteral("Unknown backfill service \"%1\"").arg(service);
        }
        if (!message.isEmpty()) {
            statusBar()->showMessage(message, 5000);
        }
    });
    connect(m_playerBar, &PlayerBar::backfillCancelRequested, this, [this]() {
        m_core->cancelBackfill();
        statusBar()->showMessage(QStringLiteral("Cancelling scrobble backfill..."), 4000);
    });
    connect(m_core, &AppCore::backfillStatusChanged, this, [this]() {
        const AppCore::BackfillStatus status = m_core->backfillStatus();
        // A running->idle transition is the finished/failed outcome: surface it
        // as a transient toast exactly once (the menu shows the same text as a
        // persistent "last outcome" line until the next run starts).
        if (m_backfillWasRunning && !status.running && !status.lastMessage.isEmpty()) {
            statusBar()->showMessage(status.lastMessage, 6000);
        }
        m_backfillWasRunning = status.running;
        updateBackfillStatusDisplay();
    });
    connect(m_playerBar, &PlayerBar::compactMenuChanged, this, &MainWindow::applyCompactMenu);
    connect(m_playerBar, &PlayerBar::alwaysShowTrayChanged, this, [this](bool enabled) {
        m_core->setTrayAlwaysVisible(enabled);
    });
    connect(m_playerBar, &PlayerBar::trackInfoPaneVisibleChanged, this, &MainWindow::applyTrackInfoPaneVisible);
    connect(m_playerBar, &PlayerBar::trackInfoPaneSettingsRequested, this, &MainWindow::configureTrackInfoPanel);
    connect(m_playerBar, &PlayerBar::albumArtResolutionRequested, this, &MainWindow::configureAlbumArtResolution);
    connect(m_playerBar, &PlayerBar::artworkCacheRequested, this, &MainWindow::configureArtworkCache);
    connect(m_playerBar, &PlayerBar::playlistMetadataDisplayRequested, this, &MainWindow::configurePlaylistMetadataDisplay);
    connect(m_playerBar, &PlayerBar::searchRankingRequested, this, &MainWindow::configureSearchRanking);
    connect(m_playerBar, &PlayerBar::memoryReclaimRequested, this, &MainWindow::configureMemoryReclaim);
    connect(m_playerBar, &PlayerBar::keybindingsRequested, this, &MainWindow::configureKeybindings);
    connect(m_playerBar, &PlayerBar::resetPanelOrderRequested, this, &MainWindow::resetPanelOrder);
    connect(m_playerBar, &PlayerBar::resetViewPreferencesRequested, this, &MainWindow::resetViewPreferences);
    connect(m_playerBar, &PlayerBar::panelOrderRequested, this, &MainWindow::openPanelOrderDialog);
    connect(m_playerBar, &PlayerBar::queueViewRequested, this, [this]() { switchMainView(MainView::Queue); });
    connect(m_playerBar, &PlayerBar::queueClearRequested, this, &MainWindow::clearQueue);
    connect(m_playerBar, &PlayerBar::queueClearPlayNextPriorityRequested, this, &MainWindow::clearPlayNextPriority);
    connect(m_playerBar, &PlayerBar::queueSaveAsRequested, this, &MainWindow::saveCurrentQueueAs);
    connect(m_playerBar, &PlayerBar::queueRestorePreviousRequested, this, &MainWindow::restorePreviousQueue);
    connect(m_playerBar, &PlayerBar::queueMergeSavedRequested, this, &MainWindow::mergeSavedQueueViaPlayNext);
    connect(m_playerBar, &PlayerBar::queueSavedLimitRequested, this, &MainWindow::configureSavedQueueLimit);
    connect(m_playerBar, &PlayerBar::stopRadioRequested, this, [this]() {
        m_core->stopRadio();
        statusBar()->showMessage(QStringLiteral("Radio stopped, queue kept"), 4000);
    });
    connect(m_playerBar, &PlayerBar::radioMenuAboutToShow, this, [this]() {
        m_playerBar->setRadioAdventurous(m_core->radioAdventurous());
        m_playerBar->setRadioAnchorMode(m_core->radioAnchorMode());
    });
    connect(m_playerBar, &PlayerBar::radioAdventurousChanged, this, [this](bool on) {
        m_core->setRadioAdventurous(on);
    });
    connect(m_playerBar, &PlayerBar::radioAnchorModeChanged, this, [this](const QString &mode) {
        m_core->setRadioAnchorMode(mode);
    });
    connect(m_playerBar, &PlayerBar::radioExplorationSettingsRequested, this, [this]() {
        bool ok = false;
        const int percent = QInputDialog::getInt(
            this, QStringLiteral("Radio exploration"),
            QStringLiteral("How far radio strays from the seed's mood (0 = conservative, 100 = adventurous):"),
            m_core->radioExploration(), 0, 100, 5, &ok);
        if (ok) {
            m_core->setRadioExploration(percent, /*persist=*/true);
        }
    });
    connect(m_playerBar, &PlayerBar::radioBatchSizeSettingsRequested, this, [this]() {
        bool ok = false;
        const int size = QInputDialog::getInt(
            this, QStringLiteral("Radio batch size"),
            QStringLiteral("Picks to queue ahead at a time (1 = generate one at a time, as needed):"),
            m_core->radioBatchSize(), 1, 100, 1, &ok);
        if (ok) {
            m_core->setRadioBatchSize(size);
        }
    });
    connect(m_playerBar, &PlayerBar::radioRefillThresholdSettingsRequested, this, [this]() {
        bool ok = false;
        const int padding = QInputDialog::getInt(
            this, QStringLiteral("Radio refill padding"),
            QStringLiteral("Start loading a new batch when this many queued tracks remain:"),
            m_core->radioRefillThreshold(), 0, 100, 1, &ok);
        if (ok) {
            m_core->setRadioRefillThreshold(padding);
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
    connect(m_playerBar, &PlayerBar::aboutRequested, this, [this]() {
        QMessageBox::about(
            this, QStringLiteral("About muzaiten"),
            QStringLiteral("<b>muzaiten</b> %1<br/>"
                           "A local-first music player with an offline recommendation engine.<br/>"
                           "Released into the public domain under the Unlicense.")
                .arg(QCoreApplication::applicationVersion().toHtmlEscaped()));
    });
    connect(m_playerBar, &PlayerBar::rediscoveryMixRequested, this, [this]() {
        startMix(QStringLiteral("rediscovery"));
    });
    connect(m_playerBar, &PlayerBar::deepCutsMixRequested, this, [this]() {
        startMix(QStringLiteral("deepcuts"));
    });
    connect(m_playerBar, &PlayerBar::playlistViewRequested, this, [this]() { switchMainView(MainView::Playlist); });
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
    connect(m_playerBar, &PlayerBar::stopRequested, m_player, &PlayerCore::stop);
    connect(m_playerBar, &PlayerBar::seekRequested, m_playback, &PlaybackBackend::seek);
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
    connect(m_trackTable, &TrackTable::startRadioRequested, this, [this](const QVector<Track> &tracks) {
        QStringList paths;
        for (const Track &track : tracks) {
            if (!track.path.isEmpty()) {
                paths.push_back(track.path);
            }
        }
        startRadioFromSeeds(paths);
    });
    connect(m_trackTable, &TrackTable::startArtistRadioRequested, this, &MainWindow::startArtistRadio);
    connect(m_rightSidebar, &RightSidebar::findFileRequested, this, &MainWindow::findTrackFile);
    connect(m_rightSidebar, &RightSidebar::propertiesRequested, this, &MainWindow::showTrackProperties);
    connect(m_rightSidebar, &RightSidebar::startRadioRequested, this, [this](const QVector<Track> &tracks) {
        QStringList paths;
        for (const Track &track : tracks) {
            if (!track.path.isEmpty()) {
                paths.push_back(track.path);
            }
        }
        startRadioFromSeeds(paths);
    });
    connect(m_rightSidebar, &RightSidebar::trackFlagChanged, this, &MainWindow::applyTrackFlag);
    connect(m_rightSidebar, &RightSidebar::saveQueueAsRequested, this, &MainWindow::saveCurrentQueueAs);
    connect(m_rightSidebar, &RightSidebar::restorePreviousQueueRequested, this, &MainWindow::restorePreviousQueue);
    connect(m_rightSidebar, &RightSidebar::unlinkQueueFromPlaylistRequested, this, &MainWindow::unlinkQueueFromPlaylist);
    connect(m_rightSidebar, &RightSidebar::trackLibraryRequested, this, &MainWindow::revealTrackInLibrary);
    connect(m_rightSidebar, &RightSidebar::artistRequested, this, &MainWindow::jumpToTrackInfoArtist);
    connect(m_rightSidebar, &RightSidebar::albumRequested, this, &MainWindow::jumpToTrackInfoAlbum);
    connect(m_playback, &PlaybackBackend::positionChanged, this, &MainWindow::updatePlaybackPosition);
    connect(m_playback, &PlaybackBackend::durationChanged, this, &MainWindow::updatePlaybackPosition);
    connect(m_playback, &PlaybackBackend::outputStatusChanged, this, &MainWindow::updateOutputIndicator);
    connect(m_playback, &PlaybackBackend::sharedEndpointChosenExternally, this, &MainWindow::adoptSharedEndpoint);
    connect(m_playback, &PlaybackBackend::stateChanged, this, [this](PlaybackBackend::State state) {
        // Buffering holds the intent to play (the output may be on its way
        // back), so the button offers a pause.
        m_playerBar->setPlaying(state == PlaybackBackend::State::Playing
                                || state == PlaybackBackend::State::Buffering);
        // AppCore handles MPRIS, listen-tracker, and scrobbler state mirroring.
        schedulePlaybackStateSave(state != PlaybackBackend::State::Playing);
        if (state != PlaybackBackend::State::Error)
            m_takeOverDeviceButton->setVisible(false);
        // Auto-release of a held card is opt-in (a takeover is deliberate). When
        // enabled, hand it back after playback goes idle for the configured time;
        // otherwise it stays ours until released explicitly.
        if (canReleaseOutputDevice()) {
            if (state == PlaybackBackend::State::Playing) {
                m_takenOverDsdReleaseTimer->stop();
            } else if (m_playbackProfile.autoReleaseExclusiveDevice
                       && (state == PlaybackBackend::State::Paused
                           || state == PlaybackBackend::State::Stopped)) {
                scheduleHeldDeviceRelease(
                    std::clamp(m_playbackProfile.autoReleaseTimeoutSec, 1, 600) * 1000);
            }
        }
    });
    connect(m_playback, &PlaybackBackend::errorOccurred, this, [this](const QString &errorString) {
        if (errorString.isEmpty())
            return;
        statusBar()->showMessage(QStringLiteral("Playback error: %1").arg(errorString), 10000);

        // A bit-perfect stream that can't open its card is almost always a busy
        // device PipeWire is still holding. Offer an in-place takeover when the
        // target really is held, instead of making the user hunt for a script.
        bool offerTakeover = false;
        if (m_playbackProfile.mode == QStringLiteral("bit-perfect")
            && !m_playbackProfile.device.isEmpty()
            && deviceErrorLooksLikeBusy(errorString)) {
            if (const auto dev = AudioDeviceControl::findSelected(m_playbackProfile.deviceId,
                                                                  m_playbackProfile.device))
                offerTakeover = dev->heldByPipeWire();
        }
        m_takeOverDeviceButton->setVisible(offerTakeover);
        m_takeOverDeviceButton->setEnabled(offerTakeover);
    });

    auto *queueShortcut = new QShortcut(QKeySequence(QStringLiteral("1")), this);
    connect(queueShortcut, &QShortcut::activated, this, [this]() {
        if (qobject_cast<QLineEdit *>(QApplication::focusWidget()) != nullptr) {
            return;
        }
        if (m_mainView == MainView::Queue) {
            ensureQueueScreen()->revealCurrentPlaying();
        } else {
            switchMainView(MainView::Queue);
        }
    });
    auto *libraryPanelsShortcut = new QShortcut(QKeySequence(QStringLiteral("2")), this);
    connect(libraryPanelsShortcut, &QShortcut::activated, this, [this]() {
        if (qobject_cast<QLineEdit *>(QApplication::focusWidget()) != nullptr) {
            return;
        }
        switchMainView(m_mainView == MainView::LibraryPanels ? MainView::LibraryMusicExplorer : MainView::LibraryPanels);
    });
    auto *fileExplorerShortcut = new QShortcut(QKeySequence(QStringLiteral("3")), this);
    connect(fileExplorerShortcut, &QShortcut::activated, this, [this]() {
        if (qobject_cast<QLineEdit *>(QApplication::focusWidget()) != nullptr) {
            return;
        }
        toggleFileExplorerView();
    });
    auto *searchShortcut = new QShortcut(QKeySequence(QStringLiteral("4")), this);
    connect(searchShortcut, &QShortcut::activated, this, [this]() {
        // While a text field has focus (including the search box), let '4' type.
        if (qobject_cast<QLineEdit *>(QApplication::focusWidget()) != nullptr) {
            return;
        }
        if (m_mainView == MainView::Search) {
            ensureSearchView()->forceRefresh();  // re-press 4 in browse mode forces a refresh
        } else {
            switchMainView(MainView::Search);
        }
    });
    auto *playlistShortcut = new QShortcut(QKeySequence(QStringLiteral("5")), this);
    connect(playlistShortcut, &QShortcut::activated, this, [this]() {
        if (qobject_cast<QLineEdit *>(QApplication::focusWidget()) != nullptr) {
            return;
        }
        switchMainView(MainView::Playlist);
    });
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
    connect(m_albumGrid, &AlbumGrid::artworkRequestSizeChanged, this, &MainWindow::scheduleArtworkBudgetUpdate);
    loadPlaybackProfile();
    loadPlaybackResumeSettings();
    loadViewSettings();
    loadSearchRankingConfig();
    adoptQueueSession();
    syncRadioUiState();
    refreshSavedQueuePlaylistEntries();
    loadExplorerState();
    m_playerBar->setScrobbleOffline(scrobbleOffline());
    configureListenBrainz();
    configureLastFm();
    loadExistingLibrary();
    // AppCore restores playback once per process.
    // Resume the lazy fill if a previous run left placeholder rows (e.g. closed
    // mid-fill or after a canceled scan). Deferred so the window shows first.
    QTimer::singleShot(0, this, [this]() { pumpMetadataFill(); });
}

MainWindow::~MainWindow()
{
    cancelSemanticStatusRequest();
    // AppCore can destroy the widget tree while playback remains live in the
    // tray. Only restore a taken-over card here during a real application quit;
    // otherwise releasing it would interrupt headless native DSD playback.
    if (m_core != nullptr && m_core->isQuitting()) {
        releaseTakenOverDsdDevice();
    }
    if (m_scanPipeline != nullptr) {
        m_scanPipeline->cancel();
    }
    if (m_scanThread != nullptr) {
        m_scanThread->quit();
        m_scanThread->wait();
    }
    if (m_fillPipeline != nullptr) {
        m_fillPipeline->cancel();
    }
    if (m_fillThread != nullptr) {
        m_fillThread->quit();
        m_fillThread->wait();
    }
    if (m_audioAnalysisProcess != nullptr) {
        m_audioAnalysisProcess->terminate();
        if (!m_audioAnalysisProcess->waitForFinished(3000)) {
            m_audioAnalysisProcess->kill();
            m_audioAnalysisProcess->waitForFinished(1000);
        }
    }
    if (m_mpdImportThread != nullptr) {
        // run() can be blocked on network I/O; cancel() (atomic) makes it and the
        // MpdClient waits return promptly. Then join unconditionally so the worker
        // never outlives the window and touches its DB connection during teardown.
        if (m_mpdImportWorker != nullptr) {
            m_mpdImportWorker->cancel();
        }
        m_mpdImportThread->quit();
        if (!m_mpdImportThread->wait(5000)) {
            m_mpdImportThread->wait();
        }
    }
    if (m_dropImportThread != nullptr) {
        // requestStop() ends matching after the current (CPU-bound, prompt) entry,
        // so the worker never outlives the window and emits into a freed DB
        // connection. Partial matches are already persisted via addItem.
        if (m_dropImportWorker != nullptr) {
            m_dropImportWorker->requestStop();
        }
        m_dropImportThread->quit();
        if (!m_dropImportThread->wait(5000)) {
            m_dropImportThread->wait();
        }
    }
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
    const QString root = QFileDialog::getExistingDirectory(this, QStringLiteral("Choose music library folder"));
    if (root.isEmpty()) {
        return;
    }

    startScan(root);
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    cancelSemanticStatusRequest();
    savePlaybackState(true);
    saveQueueState();
    saveExplorerState();
    saveAllViewSettings();
    if (!m_core->isQuitting()) {
        // Keep the window alive while a scan, fill, or MPD import is in
        // flight — those pipelines live in MainWindow and report into
        // window widgets.  Fall back to plain hide() so playback continues.
        if (m_scanThread != nullptr || m_fillThread != nullptr || m_mpdImportThread != nullptr
            || m_dropImportThread != nullptr) {
            hide();
            event->ignore();
            return;
        }
        event->ignore();
        QMetaObject::invokeMethod(m_core, &AppCore::releaseWindow, Qt::QueuedConnection);
        return;
    }
    QMainWindow::closeEvent(event);
}

void MainWindow::changeEvent(QEvent *event)
{
    QMainWindow::changeEvent(event);
    if (event->type() == QEvent::PaletteChange
        || event->type() == QEvent::ApplicationPaletteChange
        || event->type() == QEvent::StyleChange) {
        restylePanelBorders();
        if (m_playerBar != nullptr) {
            m_playerBar->scheduleThemeRefresh();
        }
    }
}

void MainWindow::persistViewState()
{
    saveAllViewSettings();
}

void MainWindow::restylePanelBorders()
{
    setStyleSheetIfChanged(m_artistSidebar, mainArtistSidebarStyleSheet(m_artistSidebar));
    setStyleSheetIfChanged(m_centerSplitter, mainCenterFrameStyleSheet(m_centerSplitter));
    setStyleSheetIfChanged(m_albumGrid, mainAlbumGridStyleSheet(m_albumGrid));
}

void MainWindow::startScan(const QString &rootPath) { m_scanController->startScan(rootPath); }
void MainWindow::startScan(const QString &rootPath, int scanRootId) { m_scanController->startScan(rootPath, scanRootId); }
void MainWindow::scanEnabledSourceDirectories() { m_scanController->scanEnabledSourceDirectories(); }
void MainWindow::forceRescanEnabledSourceDirectories() { m_scanController->forceRescanEnabledSourceDirectories(); }
void MainWindow::scanSourceRoots(const QVector<ScanRoot> &roots) { m_scanController->scanSourceRoots(roots); }
void MainWindow::startNextQueuedSourceScan() { m_scanController->startNextQueuedSourceScan(); }
void MainWindow::cancelScan() { m_scanController->cancelScan(); }
void MainWindow::ingestScanBatch(const QVector<Track> &tracks) { m_scanController->ingestScanBatch(tracks); }
void MainWindow::ingestEnumeratedPlaceholders(const QVector<Track> &tracks) { m_scanController->ingestEnumeratedPlaceholders(tracks); }
void MainWindow::scheduleIncrementalRefresh() { m_scanController->scheduleIncrementalRefresh(); }
void MainWindow::flushIncrementalRefresh() { m_scanController->flushIncrementalRefresh(); }
int MainWindow::scanProfileSetting() const { return m_scanController->scanProfileSetting(); }
int MainWindow::analysisPowerSetting() const { return m_scanController->analysisPowerSetting(); }
bool MainWindow::guessedPlaceholdersEnabled() const { return m_scanController->guessedPlaceholdersEnabled(); }
void MainWindow::ensureIngestSession() { m_scanController->ensureIngestSession(); }
void MainWindow::endIngestSessionIfIdle() { m_scanController->endIngestSessionIfIdle(); }
QStringList MainWindow::nextFillChunk() { return m_scanController->nextFillChunk(); }
void MainWindow::pumpMetadataFill() { m_scanController->pumpMetadataFill(); }
void MainWindow::startMetadataFill(const QStringList &paths) { m_scanController->startMetadataFill(paths); }
void MainWindow::finishMetadataFill(qint64 a, qint64 b, qint64 c, bool d) { m_scanController->finishMetadataFill(a, b, c, d); }
void MainWindow::ensureDirectoryScanned(const QString &directory) { m_scanController->ensureDirectoryScanned(directory); }
void MainWindow::finishScan(qint64 a, qint64 b, qint64 c, bool d) { m_scanController->finishScan(a, b, c, d); }
void MainWindow::markScannedTracksMissing(const QStringList &paths) { m_scanController->markScannedTracksMissing(paths); }

void MainWindow::removeMissingTracks()
{
    const int count = m_database->missingTrackCount();
    if (count == 0) {
        statusBar()->showMessage(QStringLiteral("No missing tracks to remove"), 5000);
        return;
    }
    const auto choice = QMessageBox::question(
        this, QStringLiteral("Remove missing tracks"),
        QStringLiteral("Permanently remove %1 track(s) whose files are gone from the library?").arg(count));
    if (choice != QMessageBox::Yes) {
        return;
    }
    const QStringList missingPaths = m_database->missingTrackPaths();
    QSet<QString> removedPaths;
    removedPaths.reserve(missingPaths.size());
    for (const QString &path : missingPaths) {
        removedPaths.insert(path);
    }
    const int removed = m_database->removeMissingTracks();
    if (removed > 0 && m_playlistDb != nullptr && m_playlistDb->markItemsMissing(missingPaths) > 0 && m_playlistView != nullptr) {
        m_playlistView->reloadItems();
        m_playlistView->reloadPlaylists();
    }
    if (removed > 0 && !removedPaths.isEmpty()) {
        QVector<int> queueRows;
        const QVector<Track> &queue = m_player->queue();
        queueRows.reserve(queue.size());
        for (int row = 0; row < queue.size(); ++row) {
            if (removedPaths.contains(queue.at(row).path)) {
                queueRows.push_back(row);
            }
        }
        if (!queueRows.isEmpty()) {
            removeQueueRows(queueRows);
        }
    }
    refreshArtists();
    refreshLibraryFileExplorer();
    statusBar()->showMessage(QStringLiteral("Removed %1 missing track(s)").arg(removed), 5000);
}


void MainWindow::onArtworkReady(const QString &token, const QImage &image, quint64 generation)
{
    if (token == QStringLiteral("current") && generation == m_currentArtGeneration && !image.isNull()) {
        m_rightSidebar->setAlbumArt(image);
        m_playerBar->setAlbumArt(image);
    }
}

void MainWindow::onArtworkMissing(const QString &token, quint64 generation)
{
    if (token == QStringLiteral("current") && generation == m_currentArtGeneration) {
        m_rightSidebar->setAlbumArt(QString());
        m_playerBar->setAlbumArt(QString());
    }
}

void MainWindow::loadExistingLibrary()
{
    const qint64 mpdSourceId = m_database->mpdSourceId();
    m_artistSidebar->setMpdAvailable(mpdSourceId > 0);
    m_artistSidebar->setLibrarySourceIndex(m_librarySource == LibrarySource::Mpd ? 1 : 0);
    if (m_librarySource == LibrarySource::Mpd && mpdSourceId <= 0) {
        m_librarySource = LibrarySource::Local;
        restoreCurrentSourceSelection();
        m_artistSidebar->setLibrarySourceIndex(0);
    }
    refreshArtists();
}

void MainWindow::refreshArtists()
{
    const QString sidebarArtistBefore = m_artistSidebar->currentArtistName();
    if (m_librarySource == LibrarySource::Mpd) {
        const qint64 sourceId = m_database->mpdSourceId();
        m_artistSidebar->setMpdAvailable(sourceId > 0);
        const QVector<Artist> artists = m_database->mpdAlbumArtists();
        m_artistSidebar->setArtists(artists);
        noteLibraryAlbumCount(artists);
        if (m_panelSearch != nullptr) {
            m_panelSearch->refreshPanel(MainPanelId::Artists);
        }
        const bool preserveNavigationCursor = !sidebarArtistBefore.isEmpty()
            && sidebarArtistBefore != m_currentArtist
            && m_artistSidebar->currentArtistName() == sidebarArtistBefore;
        if (!m_currentArtist.isEmpty()
            && (preserveNavigationCursor || m_artistSidebar->selectArtist(m_currentArtist, /*reveal=*/false))) {
            showArtist(m_currentArtist, true, false);
            return;
        }
        if (!m_currentArtist.isEmpty()) {
            m_currentArtist.clear();
            m_selectedAlbumTitles.clear();
            m_selectedAlbumTitle.clear();
            m_loadedPanelArtist.clear();
            m_loadedPanelAlbumFilter.clear();
            m_loadedPanelSource = m_librarySource;
        }
        if (!artists.isEmpty() && m_currentArtist.isEmpty()) {
            m_artistSidebar->selectArtist(artists.first().name);
            showArtist(artists.first().name, true, true);
            return;
        }
        if (artists.isEmpty()) {
            m_currentArtist.clear();
            m_selectedAlbumTitles.clear();
            m_selectedAlbumTitle.clear();
            m_loadedPanelArtist.clear();
            m_loadedPanelAlbumFilter.clear();
            m_loadedPanelSource = m_librarySource;
            rememberCurrentSourceSelection();
        }
        return;
    }

    const QVector<Artist> artists = m_database->albumArtists();
    m_artistSidebar->setArtists(artists);
    noteLibraryAlbumCount(artists);
    if (m_panelSearch != nullptr) {
        m_panelSearch->refreshPanel(MainPanelId::Artists);
    }

    const bool preserveNavigationCursor = !sidebarArtistBefore.isEmpty()
        && sidebarArtistBefore != m_currentArtist
        && m_artistSidebar->currentArtistName() == sidebarArtistBefore;
    if (!m_currentArtist.isEmpty()
        && (preserveNavigationCursor || m_artistSidebar->selectArtist(m_currentArtist, /*reveal=*/false))) {
        showArtist(m_currentArtist, true, false);
        return;
    }

    if (!m_currentArtist.isEmpty()) {
        m_currentArtist.clear();
        m_selectedAlbumTitles.clear();
        m_selectedAlbumTitle.clear();
        m_loadedPanelArtist.clear();
        m_loadedPanelAlbumFilter.clear();
        m_loadedPanelSource = m_librarySource;
    }

    if (!artists.isEmpty() && m_currentArtist.isEmpty()) {
        m_artistSidebar->selectArtist(artists.first().name);
        showArtist(artists.first().name, true, true);
        return;
    }

    if (artists.isEmpty()) {
        m_currentArtist.clear();
        m_selectedAlbumTitles.clear();
        m_selectedAlbumTitle.clear();
        m_loadedPanelArtist.clear();
        m_loadedPanelAlbumFilter.clear();
        m_loadedPanelSource = m_librarySource;
        rememberCurrentSourceSelection();
    }
}

void MainWindow::selectArtist(const QString &artistName)
{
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
    if (m_currentArtist.isEmpty()) {
        return;
    }
    QVector<Album> albums;
    if (m_librarySource == LibrarySource::Mpd) {
        albums = m_database->mpdAlbumsForArtist(m_currentArtist, mpdMusicDirectory());
    } else {
        albums = m_database->albumsForArtist(m_currentArtist);
    }
    m_albumGrid->setAlbums(albums, freshLoad);
    if (m_musicExplorerView != nullptr) {
        m_musicExplorerView->setAlbums(albums);
    }
    m_albumGrid->setSelectedAlbumTitle(m_selectedAlbumTitle);
    if (m_panelSearch != nullptr) {
        m_panelSearch->refreshPanel(MainPanelId::Albums);
    }
}

void MainWindow::refreshTrackTable()
{
    if (m_currentArtist.isEmpty()) {
        return;
    }
    // One query for the whole selection (empty = whole artist), ordered by the
    // normal album sort instead of selection order.
    if (m_librarySource == LibrarySource::Mpd) {
        m_trackTable->setTracks(m_database->mpdTracksForArtist(m_currentArtist, mpdMusicDirectory(), m_selectedAlbumTitles));
    } else {
        m_trackTable->setTracks(m_database->tracksForArtist(m_currentArtist, m_selectedAlbumTitles));
    }
    if (m_panelSearch != nullptr) {
        m_panelSearch->refreshPanel(MainPanelId::Tracks);
    }
    if (m_musicExplorerView != nullptr) {
        m_musicExplorerView->refreshExpandedTracks();
    }
}

void MainWindow::applyTrackRating(const Track &t, int r, const QString &s) { m_ratingSyncController->applyTrackRating(t, r, s); }
void MainWindow::startRatingTagSync(const QVector<Track> &t, int s) { m_ratingSyncController->startRatingTagSync(t, s); }
void MainWindow::schedulePendingRatingTagSync() { m_ratingSyncController->schedulePendingRatingTagSync(); }
void MainWindow::syncCurrentTrackRatingTags() { m_ratingSyncController->syncCurrentTrackRatingTags(); }
void MainWindow::syncCurrentArtistRatingTags() { m_ratingSyncController->syncCurrentArtistRatingTags(); }
void MainWindow::syncAllSavedRatingTags() { m_ratingSyncController->syncAllSavedRatingTags(); }
void MainWindow::retryPendingRatingTags() { m_ratingSyncController->retryPendingRatingTags(); }
void MainWindow::applyAlbumRating(const QString &a, const QString &t, int r) { m_ratingSyncController->applyAlbumRating(a, t, r); }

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

QueueScreen *MainWindow::ensureQueueScreen()
{
    if (m_queueScreen != nullptr) {
        return m_queueScreen;
    }

    m_queueScreen = new QueueScreen(m_mainStack);
    m_queueScreen->setQueueStore(m_queueStore);
    m_queueScreen->setPickReasonResolver([this](const QString &path) {
        return m_core->radioPickReason(path);
    });
    m_queueScreen->setTrackFlagResolver([this](const Track &track, const QString &flag) {
        return m_core->trackFlag(track.path, flag);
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
    m_queueScreen->setRadioActive(m_player->radioActive());

    connect(m_queueScreen, &QueueScreen::queueTrackActivated, this, [this](int index) {
        playQueueIndex(index, /*notifyScrobbler=*/true, /*startPaused=*/false, /*explicitJump=*/true);
    });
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
    connect(m_queueScreen, &QueueScreen::startRadioRequested, this, [this](const QVector<Track> &tracks) {
        QStringList paths;
        for (const Track &track : tracks) {
            if (!track.path.isEmpty()) {
                paths.push_back(track.path);
            }
        }
        startRadioFromSeeds(paths);
    });
    connect(m_queueScreen, &QueueScreen::trackFlagChanged, this, &MainWindow::applyTrackFlag);
    connect(m_queueScreen, &QueueScreen::addToPlaylistRequested, this, &MainWindow::openAddToPlaylistDialog);
    connect(m_queueScreen, &QueueScreen::saveQueueAsRequested, this, &MainWindow::saveCurrentQueueAs);
    connect(m_queueScreen, &QueueScreen::restorePreviousQueueRequested, this, &MainWindow::restorePreviousQueue);
    connect(m_queueScreen, &QueueScreen::refreshRadioPicksBelowRequested,
            this, [this](int row) { m_core->refreshRadioPicksBelow(row); });
    connect(m_queueScreen, &QueueScreen::unlinkQueueFromPlaylistRequested, this, &MainWindow::unlinkQueueFromPlaylist);
    connect(m_queueScreen, &QueueScreen::trackLibraryRequested, this, &MainWindow::revealTrackInLibrary);
    connect(m_queueScreen, &QueueScreen::viewSettingsChanged, this, &MainWindow::saveQueueScreenViewSettings);

    m_mainStack->addWidget(m_queueScreen);
    return m_queueScreen;
}

SearchView *MainWindow::ensureSearchView()
{
    if (m_searchView != nullptr) {
        return m_searchView;
    }

    m_searchView = new SearchView(m_mainStack, idleReleaseMs());
    m_searchView->setRankConfig(Search::RankConfig::fromJsonString(m_database->setting(QStringLiteral("search.ranking"))));
    m_searchView->setQueueIsPlaylistSourced(queueIsPlaylistSourced());
    m_searchView->setTrackFlagResolver([this](const Track &track, const QString &flag) {
        return m_core->trackFlag(track.path, flag);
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
        addTracksToQueue(tracks);
        playQueueIndex(static_cast<int>(m_player->queue().size()) - static_cast<int>(tracks.size()));
    });
    connect(m_searchView, &SearchView::semanticSearchRequested, this, &MainWindow::openSemanticSearchDialog);
    connect(m_searchView, &SearchView::findInLibraryRequested, this, &MainWindow::revealTrackInLibrary);
    connect(m_searchView, &SearchView::findFileRequested, this, &MainWindow::findTrackFile);
    connect(m_searchView, &SearchView::propertiesRequested, this, &MainWindow::showTrackProperties);
    connect(m_searchView, &SearchView::addToPlaylistRequested, this, &MainWindow::openAddToPlaylistDialog);
    connect(m_searchView, &SearchView::searchRankingRequested, this, &MainWindow::configureSearchRanking);
    connect(m_searchView, &SearchView::startRadioRequested, this, [this](const QVector<Track> &tracks) {
        QStringList paths;
        for (const Track &track : tracks) {
            if (!track.path.isEmpty()) {
                paths.push_back(track.path);
            }
        }
        startRadioFromSeeds(paths);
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

    const int idleMs = idleReleaseMs();
    m_libraryFileExplorer = new FileExplorerView(m_mainStack, idleMs);
    m_libraryFileExplorer->setMode(FileExplorerMode::Library);
    m_libraryFileExplorer->setModeTitle(QStringLiteral("Library Explorer"));
    m_libraryFileExplorer->setQueueIsPlaylistSourced(queueIsPlaylistSourced());

    m_freeRoamFileExplorer = new FileExplorerView(m_mainStack, idleMs);
    m_freeRoamFileExplorer->setMode(FileExplorerMode::FreeRoam);
    m_freeRoamFileExplorer->setRootPath(m_freeRoamDirectory.isEmpty() ? QDir::homePath() : m_freeRoamDirectory);
    m_freeRoamFileExplorer->setModeTitle(QStringLiteral("File System Explorer"));
    m_freeRoamFileExplorer->setQueueIsPlaylistSourced(queueIsPlaylistSourced());

    const auto trackResolver = [this](const QString &path) { return m_database->trackForPath(path); };
    m_libraryFileExplorer->setTrackResolver(trackResolver);
    m_freeRoamFileExplorer->setTrackResolver(trackResolver);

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
    connect(m_libraryFileExplorer, &FileExplorerView::trackActivated, this, &MainWindow::appendAndPlayTrack);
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
    connect(m_libraryFileExplorer, &FileExplorerView::startRadioRequested, this, [this](const QVector<Track> &tracks) {
        QStringList paths;
        for (const Track &track : tracks) {
            if (!track.path.isEmpty()) {
                paths.push_back(track.path);
            }
        }
        startRadioFromSeeds(paths);
    });
    connect(m_libraryFileExplorer, &FileExplorerView::addToPlaylistRequested, this, &MainWindow::openAddToPlaylistDialog);
    connect(m_freeRoamFileExplorer, &FileExplorerView::directoryRequested, this, &MainWindow::setFreeRoamDirectory);
    connect(m_freeRoamFileExplorer, &FileExplorerView::trackActivated, this, &MainWindow::appendAndPlayTrack);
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
    connect(m_freeRoamFileExplorer, &FileExplorerView::startRadioRequested, this, [this](const QVector<Track> &tracks) {
        QStringList paths;
        for (const Track &track : tracks) {
            if (!track.path.isEmpty()) {
                paths.push_back(track.path);
            }
        }
        startRadioFromSeeds(paths);
    });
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
    m_musicExplorerView->setTrackFlagResolver([this](const Track &track, const QString &flag) {
        return m_core->trackFlag(track.path, flag);
    });
    m_musicExplorerView->applyAlbumGridViewSettingsJson(m_albumGrid->viewSettingsJson());
    m_musicExplorerView->applyTrackTableViewSettingsJson(m_state->setting(QStringLiteral("trackTable.view")));
    m_musicExplorerView->setTrackProvider([this](const Album &album) {
        const QString albumArtist = album.albumArtistName.isEmpty() ? m_currentArtist : album.albumArtistName;
        return m_librarySource == LibrarySource::Mpd
            ? m_database->mpdTracksForArtist(albumArtist, mpdMusicDirectory(), album.title)
            : m_database->tracksForArtist(albumArtist, album.title);
    });

    connect(m_musicExplorerView, &MusicExplorerView::albumPlayNextRequested, this, &MainWindow::playNextAlbum);
    connect(m_musicExplorerView, &MusicExplorerView::albumPlayReplaceRequested, this, &MainWindow::playAlbumsReplacingQueue);
    connect(m_musicExplorerView, &MusicExplorerView::albumAddToQueueRequested, this, &MainWindow::addAlbumToQueue);
    connect(m_musicExplorerView, &MusicExplorerView::albumPlayNextTemporaryRequested, this, &MainWindow::playNextAlbumTemporary);
    connect(m_musicExplorerView, &MusicExplorerView::albumAddToQueueTemporaryRequested, this, &MainWindow::addAlbumToQueueTemporary);
    connect(m_musicExplorerView, &MusicExplorerView::albumStartRadioRequested, this, &MainWindow::startRadioFromAlbum);
    connect(m_musicExplorerView, &MusicExplorerView::albumAddToPlaylistRequested, this, [this](const QStringList &titles) {
        QVector<Track> tracks;
        for (const QString &title : titles) {
            const QVector<Track> albumTracks = m_librarySource == LibrarySource::Mpd
                ? m_database->mpdTracksForArtist(m_currentArtist, mpdMusicDirectory(), title)
                : m_database->tracksForArtist(m_currentArtist, title);
            tracks.append(albumTracks);
        }
        openAddToPlaylistDialog(tracks);
    });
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
    connect(m_musicExplorerView, &MusicExplorerView::startRadioRequested, this, [this](const QVector<Track> &tracks) {
        QStringList paths;
        for (const Track &track : tracks) {
            if (!track.path.isEmpty()) {
                paths.push_back(track.path);
            }
        }
        startRadioFromSeeds(paths);
    });
    connect(m_musicExplorerView, &MusicExplorerView::startArtistRadioRequested, this, &MainWindow::startArtistRadio);
    connect(m_musicExplorerView, &MusicExplorerView::trackFlagChanged, this, &MainWindow::applyTrackFlag);
    connect(m_musicExplorerView, &MusicExplorerView::trackRatingChanged, this, [this](const Track &track, int rating) {
        applyTrackRating(track, rating, QStringLiteral("music_explorer"));
    });
    connect(m_musicExplorerView, &MusicExplorerView::albumGridViewSettingsChanged,
            this, &MainWindow::saveMusicExplorerAlbumGridViewSettings);
    connect(m_musicExplorerView, &MusicExplorerView::trackTableViewSettingsChanged, this, &MainWindow::saveTrackTableViewSettings);

    m_libraryCenterStack->addWidget(m_musicExplorerView);
    if (!m_currentArtist.isEmpty()) {
        m_musicExplorerView->setAlbums(m_librarySource == LibrarySource::Mpd
                                           ? m_database->mpdAlbumsForArtist(m_currentArtist, mpdMusicDirectory())
                                           : m_database->albumsForArtist(m_currentArtist));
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

    m_playlistView = new PlaylistView(m_mainStack, idleReleaseMs());
    m_playlistView->setDatabase(m_playlistDb);
    m_playlistView->setTrackResolver([this](const QString &path) {
        return m_database != nullptr ? m_database->trackForPath(path) : Track();
    });
    m_playlistView->setTrackFlagResolver([this](const QString &path, const QString &flag) {
        return m_core->trackFlag(path, flag);
    });
    m_playlistView->applyViewSettingsJson(m_state->setting(QStringLiteral("playlistView.view")));
    m_playlistView->setSavedQueueEntries(savedQueuePlaylistEntries());
    m_playlistView->setQueueIsPlaylistSourced(queueIsPlaylistSourced());
    if (!m_player->currentTrack().path.isEmpty()) {
        const qint64 sourceId = m_queueSnapshotStore->sourceKind() == QStringLiteral("playlist") ? m_queueSnapshotStore->sourcePlaylistId() : 0;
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
        const QVector<Track> tracks = tracksForPaths(paths);
        if (!tracks.isEmpty()) {
            const qint64 playlistId = m_playlistView->currentPlaylistId();
            const Playlist playlist = m_playlistDb != nullptr ? m_playlistDb->playlist(playlistId) : Playlist();
            replaceQueueWithTracks(tracks, startIndex,
                                   QStringLiteral("playlist"),
                                   playlistId,
                                   playlist.name);
        }
    });
    connect(m_playlistView, &PlaylistView::addPathsToQueueRequested, this, [this](const QStringList &paths) {
        enqueueTracksFromMenu(tracksForPaths(paths), QueueAddMode::Append, false);
    });
    connect(m_playlistView, &PlaylistView::playNextPathsRequested, this, [this](const QStringList &paths) {
        enqueueTracksFromMenu(tracksForPaths(paths), QueueAddMode::PlayNext, false);
    });
    connect(m_playlistView, &PlaylistView::addPathsToQueueTemporaryRequested, this, [this](const QStringList &paths) {
        enqueueTracksFromMenu(tracksForPaths(paths), QueueAddMode::Append, true);
    });
    connect(m_playlistView, &PlaylistView::playNextPathsTemporaryRequested, this, [this](const QStringList &paths) {
        enqueueTracksFromMenu(tracksForPaths(paths), QueueAddMode::PlayNext, true);
    });
    connect(m_playlistView, &PlaylistView::propertiesForPathRequested, this, [this](const QString &path) {
        showTrackProperties(m_database->trackForPath(path));
    });
    connect(m_playlistView, &PlaylistView::trackFlagChanged, this, [this](const QString &path, const QString &flag, bool on) {
        Track track;
        track.path = path;
        applyTrackFlag(track, flag, on);
    });
    connect(m_playlistView, &PlaylistView::startRadioRequested, this, &MainWindow::startRadioFromSeeds);
    connect(m_playlistView, &PlaylistView::addSongRequested, this, &MainWindow::openPlaylistAddModal);
    connect(m_playlistView, &PlaylistView::importRequested, this, &MainWindow::openPlaylistImportDialog);
    connect(m_playlistView, &PlaylistView::importNewRequested, this, &MainWindow::importAsNewPlaylist);
    connect(m_playlistView, &PlaylistView::playlistFilesDropped, this, &MainWindow::importDroppedFiles);
    connect(m_playlistView, &PlaylistView::stopPlaylistImportRequested, this, &MainWindow::stopPlaylistImport);
    connect(m_playlistView, &PlaylistView::importInterruptRequested, this, &MainWindow::cancelDropImport);
    connect(m_playlistView, &PlaylistView::editItemRequested, this, &MainWindow::openPlaylistEditModal);
    connect(m_playlistView, &PlaylistView::resolveMultiMatchesRequested, this, &MainWindow::resolvePlaylistMultiMatches);
    connect(m_playlistView, &PlaylistView::playlistItemsChanged, this, &MainWindow::syncPlaylistBackedQueue);
    connect(m_playlistView, &PlaylistView::addToPlaylistRequested, this, [this](const QStringList &paths) {
        openAddToPlaylistDialog(tracksForPaths(paths));
    });
    connect(m_playlistView, &PlaylistView::removeAllMissingTracksRequested, this, &MainWindow::removeMissingTracks);
    connect(m_playlistView, &PlaylistView::playSavedQueueRequested, this, &MainWindow::playQueueSnapshotById);
    connect(m_playlistView, &PlaylistView::addSavedQueueToQueueRequested, this, &MainWindow::addQueueSnapshotByIdToQueue);
    connect(m_playlistView, &PlaylistView::playNextSavedQueueRequested, this, &MainWindow::playNextQueueSnapshotById);
    connect(m_playlistView, &PlaylistView::deleteSavedQueueRequested, this, &MainWindow::deleteQueueSnapshotById);
    connect(m_playlistView, &PlaylistView::deleteSavedQueuesConfirmedRequested, this,
            &MainWindow::deleteQueueSnapshotsConfirmed);
    connect(m_playlistView, &PlaylistView::trackRatingChanged, this, [this](const QString &path, int rating) {
        Track track = m_database != nullptr ? m_database->trackForPath(path) : Track();
        if (track.path.isEmpty()) {
            track.path = path;
        }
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
    m_mainView = view;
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
            musicExplorer->setAlbums(m_librarySource == LibrarySource::Mpd
                                         ? m_database->mpdAlbumsForArtist(m_currentArtist, mpdMusicDirectory())
                                         : m_database->albumsForArtist(m_currentArtist));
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

bool MainWindow::showDemoArtist(const QString &artistName)
{
    switchMainView(MainView::LibraryPanels);
    if (!m_artistSidebar->selectArtist(artistName)) {
        if (m_artistSidebar->rowCount() == 0) return true;
        m_artistSidebar->setCurrentRow(0);
    }
    showArtist(m_artistSidebar->currentArtistName(), /*forceReload=*/true, /*clearAlbumSelectionOnArtistChange=*/true);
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
    QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
    if (!m_albumGrid->selectAlbumTitleForDemo(albumTitle)) {
        m_albumGrid->setCurrentRow(0);
    }
    m_trackTable->setFocus(Qt::OtherFocusReason);
    return true;
}

bool MainWindow::showDemoNowPlaying(const QString &query, bool playing, double positionRatio, QString *error)
{
    Q_UNUSED(error);
    const QString needle = query.trimmed();

    Track track = m_database->trackForPath(needle);
    if (track.path.isEmpty()) {
        const QVector<Track> matches = m_database->searchTracksLike(needle, 1);
        if (!matches.isEmpty()) {
            track = matches.first();
        }
    }
    if (track.path.isEmpty()) {
        const QStringList terms = needle.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
        if (!terms.isEmpty()) {
            const QVector<Track> candidates = m_database->searchTracksLike(terms.first(), std::numeric_limits<int>::max());
            for (const Track &candidate : candidates) {
                const QString haystack = QStringLiteral("%1 %2 %3 %4")
                                             .arg(candidate.title,
                                                  candidate.artistName,
                                                  candidate.albumArtistName,
                                                  candidate.albumTitle)
                                             .toCaseFolded();
                const bool allTermsMatch = std::ranges::all_of(terms, [&haystack](const QString &term) {
                    return haystack.contains(term.toCaseFolded());
                });
                if (allTermsMatch) {
                    track = candidate;
                    break;
                }
            }
        }
    }
    if (track.path.isEmpty()) {
        if (!m_player->queue().isEmpty()) {
            track = m_player->queue().first();
        } else {
            const auto artists = m_database->albumArtists();
            if (!artists.isEmpty()) {
                const auto tracks = m_database->tracksForArtist(artists.first().name);
                if (!tracks.isEmpty()) track = tracks.first();
            }
        }
    }
    if (track.path.isEmpty()) return true;

    QVector<Track> queue = m_player->queue();
    auto found = std::ranges::find(queue, track.path, &Track::path);
    int index = static_cast<int>(std::distance(queue.begin(), found));
    if (found == queue.end()) queue.push_back(track);
    m_player->resetQueue(queue, index, index + 1);
    syncQueueState();

    m_player->presentTrack(track);
    const qint64 durationMs = std::max<qint64>(0, track.durationMs);
    const double safeRatio = std::clamp(positionRatio, 0.0, 1.0);
    m_playerBar->setPosition(static_cast<qint64>(std::llround(static_cast<double>(durationMs) * safeRatio)), durationMs);
    m_playerBar->setPlaying(playing);
    return true;
}

void MainWindow::showDemoPlaylist(const QString &name, const QString &trackQuery)
{
    switchMainView(MainView::Playlist);
    m_playlistView->selectForDemo(name, trackQuery);
}

void MainWindow::showDemoLibraryTrack(const QString &query)
{
    const QString album = m_albumGrid->currentAlbumTitle();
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
        m_libraryFileExplorer->selectTrackForDemo(trackQuery);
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
    if (track.path.isEmpty()) {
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
        m_trackTable->selectTrackByPath(track.path);
        if (m_panelSearch != nullptr) {
            m_panelSearch->setActivePanel(MainPanelId::Tracks, true);
        }
        break;
    }
    case MainView::LibraryMusicExplorer: {
        const QString artist = !track.albumArtistName.trimmed().isEmpty()
            ? track.albumArtistName
            : track.artistName;
        if (!artist.isEmpty()) {
            m_artistSidebar->selectArtist(artist);
            showArtist(artist, false, true);
            MusicExplorerView *musicExplorer = ensureMusicExplorerView();
            musicExplorer->selectAlbumTitle(track.albumTitle, true);
            musicExplorer->selectTrackByPath(track.path);
        }
        break;
    }
    case MainView::LibraryFileExplorer:
        ensureLibraryFileExplorer()->revealFile(track.path);
        break;
    case MainView::FreeRoamFileExplorer: {
        const QString resolved = resolvedReadPathForTrack(track);
        ensureFreeRoamFileExplorer()->revealFile(resolved.isEmpty() ? track.path : resolved);
        break;
    }
    case MainView::Search:
        // Search view has no reveal concept; switch to library panels and reveal there
        switchMainView(MainView::LibraryPanels);
        revealTrackInLibrary(track);
        break;
    case MainView::Queue:
    case MainView::Playlist:
        switchMainView(MainView::LibraryPanels);
        revealTrackInLibrary(track);
        break;
    }
}

void MainWindow::setLibraryExplorerDirectory(const QString &path)
{
    m_libraryExplorerDirectory = cleanDirectoryPath(path);
    refreshLibraryFileExplorer();
    saveMainWindowViewSettings();
    // On access: if this directory still holds enumerated-only placeholders, jump
    // it to the front of the background fill so its tags are read now.
    ensureDirectoryScanned(m_libraryExplorerDirectory);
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

void MainWindow::refreshLibraryFileExplorer()
{
    if (m_libraryFileExplorer == nullptr) {
        return;
    }
    const QStringList directories = m_database->localLibraryDirectories(m_libraryExplorerDirectory);
    const QVector<Track> tracks = m_libraryExplorerDirectory.isEmpty() ? QVector<Track>() : m_database->tracksForDirectory(m_libraryExplorerDirectory);
    if (!m_libraryExplorerDirectory.isEmpty() && directories.isEmpty() && tracks.isEmpty()) {
        m_libraryExplorerDirectory.clear();
        m_libraryFileExplorer->setRootPath(QString());
        m_libraryFileExplorer->setLibraryEntries(m_database->localLibraryDirectories(), {});
        return;
    }
    m_libraryFileExplorer->setRootPath(m_libraryExplorerDirectory);
    m_libraryFileExplorer->setLibraryEntries(directories, tracks);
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
    const QJsonArray array = snapshot.value(QStringLiteral("tracks")).toArray();
    tracks.reserve(array.size());
    for (const QJsonValue &value : array) {
        Track track = trackFromJson(value.toObject());
        if (track.path.isEmpty()) {
            continue;
        }
        // Re-resolve against the live library so stale snapshot metadata (ratings,
        // technical fields) is refreshed; keep the snapshot copy if it is gone.
        const Track refreshed = m_database->trackForPath(track.path);
        tracks.push_back(refreshed.path.isEmpty() ? track : refreshed);
    }
    return tracks;
}

QJsonObject MainWindow::loadQueueSnapshotsRoot() const { return m_queueSnapshotStore->loadQueueSnapshotsRoot(); }

void MainWindow::saveQueueSnapshotsRoot(const QJsonObject &root) { m_queueSnapshotStore->saveQueueSnapshotsRoot(root); }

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
        const QVector<Track> tracks = tracksFromSnapshotObject(snapshot);
        if (tracks.isEmpty()) {
            return;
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
            PlaylistItem item = playlistItemFromTrack(tracks.at(i), QString());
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
    pushCurrentQueueToBacklog(QString());
    QJsonObject root = loadQueueSnapshotsRoot();
    removeQueueSnapshotFromRoot(&root, queueSnapshotKey(snapshot));
    saveQueueSnapshotsRoot(root);
    adoptQueueSnapshot(snapshot, tracks, std::clamp(startIndex, 0, static_cast<int>(tracks.size()) - 1));
}

void MainWindow::addQueueSnapshotByIdToQueue(const QString &id)
{
    const QVector<Track> tracks = tracksFromSnapshotObject(queueSnapshotByKey(id));
    if (tracks.isEmpty()) {
        statusBar()->showMessage(QStringLiteral("Saved queue is empty"), 3000);
        return;
    }
    enqueueTracksFromUi(tracks, QueueAddMode::Append);
}

void MainWindow::playNextQueueSnapshotById(const QString &id)
{
    const QVector<Track> tracks = tracksFromSnapshotObject(queueSnapshotByKey(id));
    if (tracks.isEmpty()) {
        statusBar()->showMessage(QStringLiteral("Saved queue is empty"), 3000);
        return;
    }
    playNextTracks(tracks);
}

void MainWindow::deleteQueueSnapshotById(const QString &id)
{
    if (id.isEmpty()) {
        return;
    }
    QJsonObject root = loadQueueSnapshotsRoot();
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

    removeQueueSnapshotFromRoot(&root, id);
    saveQueueSnapshotsRoot(root);
    statusBar()->showMessage(QStringLiteral("Deleted \"%1\"").arg(name), 4000);
}

void MainWindow::deleteQueueSnapshotsConfirmed(const QStringList &ids)
{
    QJsonObject root = loadQueueSnapshotsRoot();
    int removed = 0;
    for (const QString &id : ids) {
        if (!id.isEmpty() && removeQueueSnapshotFromRoot(&root, id)) {
            ++removed;
        }
    }
    if (removed == 0) {
        return;
    }
    saveQueueSnapshotsRoot(root);
    statusBar()->showMessage(QStringLiteral("Deleted %1 saved queue%2")
                                 .arg(removed)
                                 .arg(removed == 1 ? QString() : QStringLiteral("s")),
                             4000);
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
    m_state->setSetting(QStringLiteral("queue.savedQueueUnlimited"), regularLimit->isChecked() ? QStringLiteral("0") : QStringLiteral("1"));
    m_state->setSetting(QStringLiteral("queue.radioSavedQueueUnlimited"), radioLimit->isChecked() ? QStringLiteral("0") : QStringLiteral("1"));
    QJsonObject root = loadQueueSnapshotsRoot();
    QJsonArray backlog = queueBacklogFromRoot(root);
    QJsonArray radioBacklog = radioQueueBacklogFromRoot(root);
    trimQueueBacklog(&backlog, savedQueueLimitSetting());
    trimQueueBacklog(&radioBacklog, radioSavedQueueLimitSetting());
    root.remove(QStringLiteral("previous"));
    root.insert(QStringLiteral("backlog"), backlog);
    root.insert(QStringLiteral("radioBacklog"), radioBacklog);
    saveQueueSnapshotsRoot(root);
    statusBar()->showMessage(QStringLiteral("Saved queue limits updated"), 4000);
}

void MainWindow::ensureCurrentQueueIdentity() { m_queueSnapshotStore->ensureCurrentQueueIdentity(); }

bool MainWindow::currentQueueBacklogEligible() const { return m_queueSnapshotStore->currentQueueBacklogEligible(); }

void MainWindow::pushCurrentQueueToBacklog(const QString &name, const QString &source) { m_queueSnapshotStore->pushCurrentQueueToBacklog(name, source); }

void MainWindow::snapshotCurrentQueueAsPrevious(const QString &source) { m_queueSnapshotStore->snapshotCurrentQueueAsPrevious(source); }

void MainWindow::markQueueAsSpontaneous(const QString &id) { m_queueSnapshotStore->markQueueAsSpontaneous(id); }

bool MainWindow::queueIsPlaylistSourced() const
{
    return m_queueSnapshotStore->sourceKind() == QStringLiteral("playlist") && m_queueSnapshotStore->sourcePlaylistId() > 0;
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
    if (tracks.isEmpty()) {
        return;
    }
    bool suppressMirror = temporary;
    if (!temporary && queueIsPlaylistSourced()) {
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

void MainWindow::adoptQueueSnapshot(const QJsonObject &snapshot, const QVector<Track> &tracks, int playIndex)
{
    if (tracks.isEmpty()) {
        return;
    }
    qint64 playlistId = snapshot.value(QStringLiteral("sourcePlaylistId")).toString().toLongLong();
    if (playlistId <= 0) playlistId = static_cast<qint64>(snapshot.value(QStringLiteral("sourcePlaylistId")).toDouble(0));
    m_queueSnapshotStore->setQueueIdentity(snapshot.value(QStringLiteral("id")).toString(),
                                          snapshot.value(QStringLiteral("sourceKind")).toString(), playlistId,
                                          snapshot.value(QStringLiteral("sourceName")).toString());
    ensureCurrentQueueIdentity();
    m_player->resetQueue(tracks);
    m_queueStore->setTracks(m_player->queue());
    // resetQueue() does not emit queueChanged, so syncQueueState() won't run here;
    // push the source-dependent UI (playlist-mirror items, merge gating) directly.
    refreshQueueSourceDependentUi();
    const int start = std::clamp(playIndex, 0, static_cast<int>(m_player->queue().size()) - 1);
    playQueueIndex(start);
}

void MainWindow::replaceQueueWithTracks(const QVector<Track> &tracks, int playIndex,
                                        const QString &sourceKind,
                                        qint64 sourcePlaylistId,
                                        const QString &sourceName)
{
    if (tracks.isEmpty()) {
        return;
    }
    // Preserve only real spontaneous queues. Source-backed album/playlist
    // playback is reconstructible from its source until it is mutated.
    snapshotCurrentQueueAsPrevious();

    m_player->resetQueue(tracks);
    m_queueSnapshotStore->setQueueIdentity(newQueueIdentity(), sourceKind, sourcePlaylistId, sourceName);
    m_queueStore->setTracks(m_player->queue());
    // resetQueue() does not emit queueChanged, so syncQueueState() won't run here;
    // push the source-dependent UI (playlist-mirror items, merge gating) directly.
    refreshQueueSourceDependentUi();
    const int start = std::clamp(playIndex, 0, static_cast<int>(m_player->queue().size()) - 1);
    playQueueIndex(start);
}

void MainWindow::restorePreviousQueue()
{
    const QJsonObject root = loadQueueSnapshotsRoot();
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
    pushCurrentQueueToBacklog(QString());
    QJsonObject updatedRoot = loadQueueSnapshotsRoot();
    removeQueueSnapshotFromRoot(&updatedRoot, choice.key);
    saveQueueSnapshotsRoot(updatedRoot);
    const int restoreIndex = std::clamp(snapshot.value(QStringLiteral("index")).toInt(0),
                                        0, static_cast<int>(tracks.size()) - 1);
    adoptQueueSnapshot(snapshot, tracks, restoreIndex);
    statusBar()->showMessage(QStringLiteral("Restored \"%1\" (%2 tracks)").arg(choice.name).arg(tracks.size()), 4000);
}

void MainWindow::saveCurrentQueueAs()
{
    if (m_player->queue().isEmpty()) {
        statusBar()->showMessage(QStringLiteral("Queue is empty"), 3000);
        return;
    }
    QJsonObject root = loadQueueSnapshotsRoot();
    const QString defaultName = nextSavedQueueName(root);
    bool ok = false;
    const QString name = QInputDialog::getText(this, QStringLiteral("Save queue as"),
                                               QStringLiteral("Queue-playlist name:"),
                                               QLineEdit::Normal, defaultName, &ok)
                             .trimmed();
    if (!ok || name.isEmpty()) {
        return;
    }
    QJsonArray saved = root.value(QStringLiteral("saved")).toArray();
    // Replace any existing snapshot with the same name, else append.
    ensureCurrentQueueIdentity();
    QJsonObject snapshot = queueSnapshotObject(name);
    snapshot.insert(QStringLiteral("id"), newQueueIdentity());
    bool replaced = false;
    for (qsizetype i = 0; i < saved.size(); ++i) {
        if (saved.at(i).toObject().value(QStringLiteral("name")).toString() == name) {
            saved.replace(i, snapshot);
            replaced = true;
            break;
        }
    }
    if (!replaced) {
        saved.append(snapshot);
    }
    root.insert(QStringLiteral("saved"), saved);
    saveQueueSnapshotsRoot(root);
    statusBar()->showMessage(QStringLiteral("Saved queue \"%1\"").arg(name), 4000);
}

void MainWindow::mergeSavedQueueViaPlayNext()
{
    const QJsonObject root = loadQueueSnapshotsRoot();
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
    playNextTracks(tracks);
    statusBar()->showMessage(QStringLiteral("Merged \"%1\" (%2 tracks)").arg(choice.name).arg(tracks.size()), 4000);
}

void MainWindow::loadExplorerState()
{
    const QJsonObject root = QJsonDocument::fromJson(m_state->setting(QStringLiteral("libraryExplorer.state")).toUtf8()).object();
    m_librarySource = root.value(QStringLiteral("source")).toString() == QStringLiteral("mpd") ? LibrarySource::Mpd : LibrarySource::Local;
    m_localArtist = root.value(QStringLiteral("localArtist")).toString(root.value(QStringLiteral("artist")).toString());
    m_localAlbumTitle = root.value(QStringLiteral("localAlbum")).toString(root.value(QStringLiteral("album")).toString());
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
    QJsonObject root;
    root.insert(QStringLiteral("compactMenu"), compact);
    m_state->setSetting(QStringLiteral("playerBar.view"), QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact)));
}

void MainWindow::rememberCurrentSourceSelection()
{
    if (m_librarySource == LibrarySource::Mpd) {
        m_mpdArtist = m_currentArtist;
        m_mpdAlbumTitle = albumFilterKey(m_selectedAlbumTitles);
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
    } else {
        m_currentArtist = m_localArtist;
        m_selectedAlbumTitles = normalizedAlbumTitles(m_localAlbumTitle.split(QChar(kAlbumFilterSeparator)));
    }
    m_selectedAlbumTitle = m_selectedAlbumTitles.size() == 1 ? m_selectedAlbumTitles.first() : QString();
}

void MainWindow::loadPlaybackProfile()
{
    m_playbackProfile = m_core->activePlaybackProfile();
    // The cached hw:N can drift across reboots / device launch order; recover
    // the current index from the stable device id when we have one. When the
    // card is absent the saved number stays a stale cache: the backend checks
    // the identity again before opening and waits instead.
    if (m_playbackProfile.mode == QStringLiteral("bit-perfect")
        && !m_playbackProfile.deviceId.isEmpty()) {
        const AudioDeviceControl::DirectTarget target =
            m_directDevices->resolve(m_playbackProfile.deviceId, m_playbackProfile.device);
        if (target.status == AudioDeviceControl::DirectTarget::Status::Resolved) {
            m_playbackProfile.device = target.hwPath;
        }
    }
    m_core->setActivePlaybackProfile(m_playbackProfile);
    m_playback->setProfile(m_playbackProfile);
    m_playerBar->setVolumeControlEnabled(m_playbackProfile.softwareVolume);
}

void MainWindow::savePlaybackProfile()
{
    if (!m_core->saveActivePlaybackProfile(m_playbackProfile)) {
        qWarning("muzaiten: could not save output profile: %s", qPrintable(m_core->playbackProfileSaveError()));
        statusBar()->showMessage(QStringLiteral("Could not save output profile: %1")
                                     .arg(m_core->playbackProfileSaveError()), 8000);
    }
}

void MainWindow::loadPlaybackResumeSettings()
{
    const QJsonObject root = QJsonDocument::fromJson(m_database->setting(QStringLiteral("playback.resumeSettings")).toUtf8()).object();
    m_savePlaybackPositionEnabled = root.value(QStringLiteral("savePosition")).toBool(true);
    m_restorePlaybackStateEnabled = root.value(QStringLiteral("restorePlaybackState")).toBool(true);
}

void MainWindow::savePlaybackResumeSettings()
{
    QJsonObject root;
    root.insert(QStringLiteral("savePosition"), m_savePlaybackPositionEnabled);
    root.insert(QStringLiteral("restorePlaybackState"), m_restorePlaybackStateEnabled);
    m_database->setSetting(QStringLiteral("playback.resumeSettings"), QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact)));
}

void MainWindow::schedulePlaybackStateSave(bool immediate)
{
    if (!m_savePlaybackPositionEnabled && !m_restorePlaybackStateEnabled) {
        return;
    }
    if (immediate) {
        savePlaybackState();
        return;
    }
    if (m_playbackStateSaveTimer != nullptr) {
        m_playbackStateSaveTimer->start();
    }
}

void MainWindow::savePlaybackState(bool force)
{
    if (!m_savePlaybackPositionEnabled && !m_restorePlaybackStateEnabled) {
        return;
    }

    const qint64 positionMs = m_savePlaybackPositionEnabled ? std::max<qint64>(0, m_playback->position()) : 0;
    const PlaybackBackend::State state = m_playback->state();
    // Waiting for an output keeps the intent to play across a restart.
    const QString stateName = playbackStateName(state == PlaybackBackend::State::Buffering
                                                    ? PlaybackBackend::State::Playing : state);
    const bool meaningfulPositionChange = std::llabs(positionMs - m_lastSavedPlaybackPositionMs) >= 5000;
    const bool stateChanged = stateName != m_lastSavedPlaybackState;
    const bool trackChanged = m_player->currentTrack().path != m_lastSavedPlaybackTrackPath;
    if (!force && !meaningfulPositionChange && !stateChanged && !trackChanged) {
        return;
    }

    QJsonObject root;
    root.insert(QStringLiteral("queueIndex"), m_player->queueIndex());
    root.insert(QStringLiteral("trackPath"), m_player->currentTrack().path);
    root.insert(QStringLiteral("positionMs"), QString::number(positionMs));
    root.insert(QStringLiteral("state"), stateName);
    m_state->setSetting(QStringLiteral("playback.state"), QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact)));
    m_lastSavedPlaybackPositionMs = positionMs;
    m_lastSavedPlaybackTrackPath = m_player->currentTrack().path;
    m_lastSavedPlaybackState = stateName;
}

void MainWindow::restoreSavedPlaybackState()
{
    if (!m_restorePlaybackStateEnabled) {
        return;
    }

    const QJsonObject root = QJsonDocument::fromJson(m_state->setting(QStringLiteral("playback.state")).toUtf8()).object();
    const int queueIndex = root.value(QStringLiteral("queueIndex")).toInt(-1);
    const QString trackPath = root.value(QStringLiteral("trackPath")).toString();
    const qint64 positionMs = root.value(QStringLiteral("positionMs")).toString().toLongLong();
    const QString state = root.value(QStringLiteral("state")).toString(QStringLiteral("stopped"));
    if (queueIndex < 0 || queueIndex >= m_player->queue().size() || trackPath.isEmpty()
        || m_player->queue().at(queueIndex).path != trackPath) {
        return;
    }
    if (state != QStringLiteral("playing") && state != QStringLiteral("paused")) {
        return;
    }

    resumePlaybackAt(queueIndex, positionMs, /*playing=*/state == QStringLiteral("playing"),
                     /*settleDelayMs=*/250);
}

void MainWindow::resumePlaybackAt(int queueIndex, qint64 positionMs, bool playing, int settleDelayMs)
{
    // For a paused resume, load the source directly into PAUSED state so the
    // audio device is never opened and no audio blip occurs. For a playing
    // resume, start normally; the backend will be in Playing state by the time
    // the settle timer fires.
    // Either way, skip scrobbler notification here — the backend transiently
    // reports states while starting up. Notify only when the session is
    // genuinely playing (checked in the settle timer below).
    const quint64 stopAfterTriggerGeneration = m_stopAfterTriggerGeneration;
    playQueueIndex(queueIndex, /*notifyScrobbler=*/false, /*startPaused=*/!playing);
    // The settle step belongs to this start: a newer track, seek, stop or
    // output choice in the meantime supersedes it.
    const quint64 transportRequests = m_playback->transportRequests();
    const quint64 outputTransition = m_outputTransitionGeneration;
    const QString trackPath = m_player->currentTrack().path;
    const int startedIndex = m_player->queueIndex();
    QTimer::singleShot(settleDelayMs, this, [this, positionMs, playing, stopAfterTriggerGeneration,
                                             transportRequests, outputTransition, trackPath, startedIndex]() {
        if (stopAfterTriggerGeneration != m_stopAfterTriggerGeneration
            || transportRequests != m_playback->transportRequests()
            || outputTransition != m_outputTransitionGeneration
            || startedIndex != m_player->queueIndex() || trackPath != m_player->currentTrack().path) {
            return;
        }
        if (positionMs > 0) {
            m_playback->seek(positionMs);
            m_playerBar->setPosition(positionMs, std::max<qint64>(m_playback->duration(), m_player->currentTrack().durationMs));
            m_mpris->setPositionMs(positionMs);
        }
        // Resume the scrobble session at the restored position rather than
        // starting a fresh one (which would lose already-elapsed time and
        // re-scrobble tracks that crossed the threshold before the restart).
        // For a paused resume, set up the session now so that when the user
        // later hits play, playbackStateChanged() continues the session
        // (including sending a rate-limited "now playing") without waiting
        // for the next track.
        const bool actuallyPlaying = playing
            && m_playback->state() == PlaybackBackend::State::Playing;
        m_core->resumeScrobblers(m_player->currentTrack(), std::max<qint64>(0, positionMs), actuallyPlaying);
        const bool restoredIntent = actuallyPlaying
            || (!playing && m_playback->state() == PlaybackBackend::State::Paused);
        if (restoredIntent && m_profileTakeoverResumePending
            && m_player->currentTrack().path == m_profileTakeoverTrackPath) {
            m_profileTakeoverResumePending = false;
        }
        savePlaybackState(true);
    });
}

void MainWindow::configurePlaybackProfile()
{
    PlaybackProfileDialog dialog(this);
    const QString sharedChoice = m_playbackProfile.sharedSink.isEmpty()
        ? QStringLiteral("auto") : m_playbackProfile.sharedSink;
    dialog.setSharedEndpoints(m_playback->sharedEndpoints(sharedChoice), m_playback->supportsSharedEndpoint());
    dialog.setOutputStatus(m_playback->outputStatus());
    const QMetaObject::Connection statusUpdates = connect(
        m_playback, &PlaybackBackend::outputStatusChanged, &dialog,
        [this, &dialog]() { dialog.setOutputStatus(m_playback->outputStatus()); });
    dialog.setProfile(m_playbackProfile);
    const int result = dialog.exec();
    disconnect(statusUpdates);
    if (result != QDialog::Accepted) {
        return;
    }
    const PlaybackProfile previous = m_playbackProfile;
    applyProfileTransition(previous, dialog.profile(),
                           dialog.releasedDeviceHw(), dialog.releasedSinkNodeId());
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

void MainWindow::adoptSharedEndpoint(const QString &name, const QString &label)
{
    // The backend requests the route and AppCore owns its current profile;
    // keep this window's copy in step.
    m_playbackProfile.sharedEndpoint = name;
    m_playbackProfile.sharedEndpointLabel = label;
    if (!m_core->playbackProfileSaveError().isEmpty()) {
        statusBar()->showMessage(QStringLiteral("Output changed for this session; could not save it: %1")
                                     .arg(m_core->playbackProfileSaveError()), 8000);
        return;
    }
    statusBar()->showMessage(QStringLiteral("Output set to %1, as chosen in a mixer")
                                 .arg(label.isEmpty() ? name : label), 6000);
}

void MainWindow::applyProfileTransition(const PlaybackProfile &previous, const PlaybackProfile &next,
                                        const QString &manuallyReleasedHw, int manualSinkNodeId)
{
    // The single hand-off path shared by every output transition — the profile
    // dialog, the "Release device" action, and the idle auto-release timer. It
    // frees any exclusively-held card before the new sink is built and resumes the
    // current track through it. Keeping it in one place is what makes the delicate
    // bit-perfect→shared PipeWire hand-back behave identically everywhere.
    m_playbackProfile = next;
    savePlaybackProfile();
    m_playerBar->setVolumeControlEnabled(m_playbackProfile.softwareVolume);

    // Capture what to resume after the output is rebuilt: the same track at the
    // same elapsed position and play/pause state it had before the switch.
    // Buffering is a wait for a missing output with the intent to play, held
    // at its position: choosing another output resumes it there. A paused
    // wait reports Paused and stays paused.
    const PlaybackBackend::State priorState = m_playback->state();
    const int queueIndex = m_player->queueIndex();
    const qint64 positionMs = m_playback->position();
    const bool wasPlaying = priorState == PlaybackBackend::State::Playing
        || priorState == PlaybackBackend::State::Buffering;
    const bool wasActive = queueIndex >= 0
        && (wasPlaying || priorState == PlaybackBackend::State::Paused);
    if (next.mode == QStringLiteral("bit-perfect") && wasActive) {
        m_profileTakeoverResumePending = true;
        m_profileTakeoverTrackPath = m_player->currentTrack().path;
        m_profileTakeoverPositionMs = positionMs;
        m_profileTakeoverWasPlaying = wasPlaying;
    }

    // Free a card we were holding exclusively *before* the new sink is built, so
    // a shared sink targeting that same device isn't left silent (and a stale
    // bit-perfect/DSD takeover isn't stranded).
    int previousSinkNodeId = manualSinkNodeId;
    QString releasedId;
    QString releasedHw = releaseDeviceForProfileSwitch(previous, next, &previousSinkNodeId, &releasedId);
    if (releasedHw.isEmpty() && next.mode == QStringLiteral("shared")
        && !manuallyReleasedHw.isEmpty() && manuallyReleasedHw == previous.device) {
        // A caller (the dialog) can hand the card back before arriving here. Its
        // saved pre-release node id lets the hand-off wait distinguish the old sink
        // from the one WirePlumber will create after the change settles.
        releasedHw = manuallyReleasedHw;
        releasedId = previous.deviceId;
    }
    applyOutputProfile(next, releasedHw, previousSinkNodeId,
                       queueIndex, positionMs, wasActive, wasPlaying, releasedId);
}

void MainWindow::applyOutputProfile(const PlaybackProfile &next, const QString &releasedHw,
                                    int previousSinkNodeId, int queueIndex, qint64 positionMs,
                                    bool wasActive, bool wasPlaying, const QString &releasedId)
{
    PlaybackProfile applied = next;
    if (!releasedHw.isEmpty() && applied.mode == QStringLiteral("shared")) {
        // Keep the physical release separate from the persisted shared profile:
        // this one rebuilt sink must be pinned to the card we just returned.
        // Otherwise WirePlumber can select the first available loopback during
        // the device's delayed graph rebuild, leaving the new stream silent.
        applied.device = releasedHw;
    }
    const quint64 stopAfterTriggerGeneration = m_stopAfterTriggerGeneration;
    const quint64 transition = ++m_outputTransitionGeneration;
    const QString saveError = m_core->playbackProfileSaveError();
    const auto showStatus = [this, saveError](const QString &message, int durationMs) {
        if (saveError.isEmpty()) {
            statusBar()->showMessage(message, durationMs);
        } else {
            statusBar()->showMessage(QStringLiteral("Output changed for this session; could not save it: %1")
                                         .arg(saveError), 8000);
        }
    };
    const auto apply = [this, applied, releasedId, queueIndex, positionMs, wasActive, wasPlaying,
                        stopAfterTriggerGeneration, transition, showStatus]() {
        if (transition != m_outputTransitionGeneration) {
            return;  // a newer output choice owns the backend now
        }
        PlaybackProfile target = applied;
        if (!releasedId.isEmpty() && !target.device.isEmpty()) {
            // Pin the returned card only if its number still names it.
            const auto dev = AudioDeviceControl::findByStableId(releasedId);
            if (!dev || dev->hwPath != target.device) {
                target.device.clear();
            }
        }
        m_playback->setProfile(target);
        if (wasActive && stopAfterTriggerGeneration == m_stopAfterTriggerGeneration) {
            // Re-open the current track at the captured position; the settle
            // delay lets the freshly-built sink preroll before the seek.
            resumePlaybackAt(queueIndex, positionMs, wasPlaying, /*settleDelayMs=*/600);
        }
        showStatus(QStringLiteral("Playback output updated"), 3000);
    };

    // Figure out which device-ownership change (if any) must settle first:
    //  - released a card (→ shared): wait for PipeWire to reclaim it (held=true).
    //  - switching to bit-perfect: wait for its device to be free/taken-over.
    QString waitHw;
    QString waitId;
    bool wantHeld = false;
    if (!releasedHw.isEmpty()) {
        waitHw = releasedHw;
        waitId = releasedId;
        wantHeld = true;
    } else if (next.mode == QStringLiteral("bit-perfect") && !next.device.isEmpty()) {
        // No takeover has happened yet: open immediately and let the existing
        // busy-device error offer the explicit Take over action. Waiting here
        // cannot free a card PipeWire still owns; it only delays that action.
        const auto dev = AudioDeviceControl::findSelected(next.deviceId, next.device);
        if (dev && !dev->heldByPipeWire()) {
            waitHw = dev->hwPath;
            waitId = next.deviceId;
            wantHeld = false;
        }
    }

    if (waitHw.isEmpty()) {
        apply();
        return;
    }
    showStatus(QStringLiteral("Switching output…"), 10000);
    waitForDeviceOwnership(waitHw, waitId, wantHeld, previousSinkNodeId, apply);
}

void MainWindow::waitForDeviceOwnership(const QString &hw, const QString &stableId, bool wantHeld,
                                        int previousSinkNodeId, std::function<void()> done)
{
    const quint64 transition = m_outputTransitionGeneration;
    const auto ready = [hw, stableId, wantHeld, previousSinkNodeId](const AudioDeviceControl::Snapshot &graph) {
        const auto dev = AudioDeviceControl::findSelected(graph, stableId, hw);
        if (wantHeld) {
            // An identified card that is gone will not bring a sink back, and
            // its old number may already belong to another card.
            if (!stableId.isEmpty() && !dev) {
                return true;
            }
            // We handed the card back to PipeWire: the profile flips instantly,
            // but the sink node (and any loopbacks re-linking off it) lag a few
            // seconds. Wait for the node so shared playback isn't rebuilt onto a
            // not-yet-present device and left silent.
            const int sinkNodeId = AudioDeviceControl::sinkNodeId(graph, dev ? dev->hwPath : hw);
            return sinkNodeId >= 0 && (previousSinkNodeId < 0 || sinkNodeId != previousSinkNodeId);
        }
        // A profile can report Off before the old Audio/Sink is actually gone.
        // Wait for both conditions before opening the ALSA device directly. A
        // card that is gone leaves nothing to wait for; a direct open checks
        // its identity itself and waits.
        return !dev || (!dev->heldByPipeWire() && !AudioDeviceControl::sinkNodeReady(graph, dev->hwPath));
    };
    // The card usually changes hands within 2–5 s. After eleven checks (about
    // ten seconds while PipeWire answers promptly) the change is applied anyway
    // (best effort: a stuck device then surfaces its own error/takeover
    // affordance rather than hanging the switch).
    auto *wait = new DeviceOwnershipWait(
        ready, [this, transition]() { return transition == m_outputTransitionGeneration; }, std::move(done), this);
    wait->check();
}

QString MainWindow::releaseDeviceForProfileSwitch(const PlaybackProfile &previous,
                                                  const PlaybackProfile &next,
                                                  int *previousSinkNodeId, QString *releasedId)
{
    // Which card, if any, were we holding exclusively under the old profile?
    // A tracked DSD takeover takes precedence; otherwise a bit-perfect profile
    // implies its configured hw device is (or will be) held Off.
    QString heldHw = m_takenOverDsdDevice;
    QString heldId = m_takenOverDsdDeviceId;
    int restoreProfile = m_takenOverDsdRestoreProfile;
    if (heldHw.isEmpty() && previous.mode == QStringLiteral("bit-perfect")) {
        heldHw = previous.device;
        heldId = previous.deviceId;
        restoreProfile = -1;  // restore to the best audio profile
    }
    if (heldHw.isEmpty()) {
        return {};
    }
    // Still bit-perfect on the very same card: keep the exclusive hold.
    if (next.mode == QStringLiteral("bit-perfect")
        && (heldId.isEmpty() ? next.device == heldHw : next.deviceId == heldId)) {
        return {};
    }
    bool released = false;
    bool alreadyReleased = false;
    // Only the card we hold, by identity: another card now numbered like it
    // is none of our business.
    const auto dev = AudioDeviceControl::findSelected(heldId, heldHw);
    if (dev) {
        heldHw = dev->hwPath;
    }
    if (!dev || dev->heldByPipeWire()) {
        // Already owned by PipeWire (nothing to hand back) — just drop our
        // bookkeeping below if it pointed here.
        alreadyReleased = dev && next.mode == QStringLiteral("shared");
        if (alreadyReleased
            && (m_playback->state() == PlaybackBackend::State::Playing
                || m_playback->state() == PlaybackBackend::State::Paused)) {
            // The dialog returned this card while the old direct pipeline was
            // still active. Stop it before waiting for the replacement sink.
            m_playback->stop();
        }
    } else {
        // Do not let the old direct ALSA pipeline continue while PipeWire is
        // reclaiming this card. Apart from making the transition sound as if it
        // has not started, that leaves two owners racing the same hardware and
        // can delay WirePlumber's sink recreation. The caller captured the
        // queue position/state before arriving here and will reopen it only
        // after the replacement shared sink is usable.
        if (m_playback->state() == PlaybackBackend::State::Playing
            || m_playback->state() == PlaybackBackend::State::Paused) {
            m_playback->stop();
        }
        if (previousSinkNodeId != nullptr && *previousSinkNodeId < 0) {
            *previousSinkNodeId = AudioDeviceControl::sinkNodeId(heldHw);
        }
        QString error;
        if (AudioDeviceControl::release(*dev, restoreProfile, &error)) {
            statusBar()->showMessage(
                QStringLiteral("Released %1 back to PipeWire").arg(dev->description), 3000);
            released = true;
        } else {
            statusBar()->showMessage(
                QStringLiteral("Could not release %1: %2").arg(heldHw, error), 6000);
            return {};
        }
    }
    if (!m_takenOverDsdDevice.isEmpty()
        && (m_takenOverDsdDeviceId.isEmpty() ? m_takenOverDsdDevice == heldHw
                                             : m_takenOverDsdDeviceId == heldId)) {
        m_takenOverDsdReleaseTimer->stop();
        m_takenOverDsdDevice.clear();
        m_takenOverDsdDeviceId.clear();
        m_takenOverDsdRestoreProfile = -1;
        m_playerBar->setReleaseDeviceVisible(false);
    }
    // A shared target needs the freshly recreated sink even if the dialog
    // released it just before OK. A BP→different-BP change instead waits for
    // the new direct card in applyOutputProfile().
    const bool handedBack = next.mode == QStringLiteral("shared") && (released || alreadyReleased);
    if (handedBack && releasedId != nullptr) {
        *releasedId = heldId;
    }
    return handedBack ? heldHw : QString();
}

void MainWindow::attemptDeviceTakeover()
{
    ++m_outputTransitionGeneration;
    const auto dev = AudioDeviceControl::findSelected(m_playbackProfile.deviceId, m_playbackProfile.device);
    if (!dev) {
        statusBar()->showMessage(QStringLiteral("That device is no longer available"), 5000);
        m_takeOverDeviceButton->setVisible(false);
        return;
    }

    m_takeOverDeviceButton->setEnabled(false);
    QString error;
    if (!AudioDeviceControl::takeOver(*dev, &error)) {
        statusBar()->showMessage(QStringLiteral("Takeover failed: %1").arg(error), 8000);
        m_takeOverDeviceButton->setEnabled(true);
        return;
    }
    statusBar()->showMessage(
        QStringLiteral("Took over %1, retrying playback").arg(dev->description), 4000);
    m_takeOverDeviceButton->setVisible(false);

    // Reopen only once PipeWire has removed the old Audio/Sink. A profile flip
    // to Off is visible before its kernel device is fully released.
    const int index = m_player->queueIndex();
    // Prefer the exact profile-switch snapshot. The failed direct pipeline can
    // transiently report position 0 before entering Error, so the generic
    // "last healthy" sample is not reliable for this recovery.
    const bool profileSwitchTrack = m_profileTakeoverResumePending
        && index >= 0 && index < m_player->queue().size()
        && m_player->queue().at(index).path == m_profileTakeoverTrackPath;
    const bool sameTrack = index >= 0 && index < m_player->queue().size()
        && m_player->queue().at(index).path == m_lastHealthyTrackPath;
    const qint64 resumePositionMs = profileSwitchTrack ? m_profileTakeoverPositionMs
        : (sameTrack ? m_lastHealthyPositionMs : 0);
    const bool resumePlaying = profileSwitchTrack ? m_profileTakeoverWasPlaying : true;
    waitForDeviceOwnership(dev->hwPath, m_playbackProfile.deviceId, /*wantHeld=*/false,
                           /*previousSinkNodeId=*/-1, [this, index, resumePositionMs, resumePlaying]() {
        if (index >= 0 && index < m_player->queue().size())
            resumePlaybackAt(index, resumePositionMs, resumePlaying, /*settleDelayMs=*/250);
    });
}

void MainWindow::showDsdTakeoverPrompt(const Track &track, const QString &device)
{
    Q_UNUSED(track);
    if (device.isEmpty()) {
        m_player->resolveDsdTakeover(false);
        return;
    }
    m_dsdTakeoverPromptActive = true;
    m_pendingDsdTakeoverDevice = device;
    const auto dev = AudioDeviceControl::findSelected(m_playbackProfile.deviceId, device);
    m_pendingDsdTakeoverName = dev ? dev->description : device;
    m_dsdTakeoverSecondsRemaining = 10;
    updateDsdTakeoverPromptText();
    m_dsdTakeoverPromptTimer->start();
}

void MainWindow::updateDsdTakeoverPromptText()
{
    if (!m_dsdTakeoverPromptActive) {
        return;
    }
    const QString text = QStringLiteral("DSD needs %1. Take over for bit-perfect playback? Skipping in %2s")
                             .arg(m_pendingDsdTakeoverName)
                             .arg(m_dsdTakeoverSecondsRemaining);
    statusBar()->showMessage(text);
    m_takeOverDeviceButton->setText(QStringLiteral("Take over DSD (%1s)").arg(m_dsdTakeoverSecondsRemaining));
    m_takeOverDeviceButton->setToolTip(text);
    m_takeOverDeviceButton->setEnabled(true);
    m_takeOverDeviceButton->setVisible(true);
}

void MainWindow::resolveDsdTakeoverPrompt(bool accepted)
{
    if (!m_dsdTakeoverPromptActive) {
        return;
    }
    m_dsdTakeoverPromptTimer->stop();
    m_dsdTakeoverPromptActive = false;
    const QString devicePath = m_pendingDsdTakeoverDevice;
    m_pendingDsdTakeoverDevice.clear();
    m_takeOverDeviceButton->setVisible(false);
    m_takeOverDeviceButton->setText(QStringLiteral("Take over device"));
    m_takeOverDeviceButton->setToolTip(
        QStringLiteral("Free the audio device from PipeWire and retry bit-perfect playback"));

    if (!accepted) {
        m_player->resolveDsdTakeover(false);
        return;
    }

    // The prompt waited up to ten seconds: take over the card the identity
    // names now, never whatever holds the number it had when asked.
    const auto dev = AudioDeviceControl::findSelected(m_playbackProfile.deviceId, devicePath);
    if (!dev) {
        statusBar()->showMessage(QStringLiteral("The requested DSD device is no longer available"), 8000);
        m_player->resolveDsdTakeover(false);
        return;
    }
    ++m_outputTransitionGeneration;

    bool tookOver = false;
    if (dev->heldByPipeWire()) {
        QString error;
        if (!AudioDeviceControl::takeOver(*dev, &error)) {
            statusBar()->showMessage(QStringLiteral("DSD takeover failed: %1").arg(error), 8000);
            m_player->resolveDsdTakeover(false);
            return;
        }
        tookOver = true;
        m_takenOverDsdDevice = dev->hwPath;
        m_takenOverDsdDeviceId = dev->stableId;
        m_takenOverDsdRestoreProfile = dev->currentProfileIndex;
        m_playerBar->setReleaseDeviceVisible(true);
        statusBar()->showMessage(QStringLiteral("Took over %1 for native DSD playback").arg(dev->description), 4000);

        // A confirmed DSD takeover is an explicit switch to exclusive output.
        // Keep subsequent PCM tracks on the already-free ALSA device instead of
        // immediately racing PipeWire to restore shared routing after this DSD
        // track. Switching back to Shared remains explicit and releases the card.
        if (m_playbackProfile.mode != QStringLiteral("bit-perfect")) {
            m_playbackProfile.mode = QStringLiteral("bit-perfect");
            m_playbackProfile.sink = QStringLiteral("alsa");
            m_playbackProfile.device = dev->hwPath;
            m_playbackProfile.deviceId = dev->stableId;
            m_playbackProfile.deviceLabel = dev->description;
            m_playbackProfile.softwareVolume = false;
            m_playbackProfile.allowResample = false;
            m_playbackProfile.releaseSinkOnPause = true;
            savePlaybackProfile();
            m_playback->setProfile(m_playbackProfile);
            m_playerBar->setVolumeControlEnabled(m_playbackProfile.softwareVolume);
        }
    }

    // PipeWire needs a brief moment to drop the card after switching its profile
    // to Off. The PlayerCore request remains pending during this delay and safely
    // becomes a no-op if the user selects another track in the meantime.
    const quint64 transition = m_outputTransitionGeneration;
    const auto start = [this, transition]() {
        if (transition == m_outputTransitionGeneration) {
            m_player->resolveDsdTakeover(true);
        } else {
            m_player->resolveDsdTakeover(false);
        }
    };
    if (tookOver) {
        QTimer::singleShot(400, this, start);
    } else {
        start();
    }
}

void MainWindow::scheduleHeldDeviceRelease(int delayMs)
{
    if (!canReleaseOutputDevice()) {
        return;
    }
    m_takenOverDsdReleaseTimer->start(delayMs);
}

void MainWindow::releaseTakenOverDsdDevice()
{
    if (m_takenOverDsdDevice.isEmpty()) {
        return;
    }
    m_takenOverDsdReleaseTimer->stop();
    const auto dev = AudioDeviceControl::findSelected(m_takenOverDsdDeviceId, m_takenOverDsdDevice);
    if (!dev) {
        statusBar()->showMessage(QStringLiteral("The taken-over DSD device is no longer available"), 8000);
        m_takenOverDsdDevice.clear();
        m_takenOverDsdDeviceId.clear();
        m_takenOverDsdRestoreProfile = -1;
        m_playerBar->setReleaseDeviceVisible(false);
        if (isHidden() && m_core != nullptr && !m_core->isQuitting()) {
            m_core->releaseWindow();
        }
        return;
    }

    QString error;
    if (!AudioDeviceControl::release(*dev, m_takenOverDsdRestoreProfile, &error)) {
        statusBar()->showMessage(QStringLiteral("Could not release %1: %2").arg(dev->description, error), 8000);
        m_playerBar->setReleaseDeviceVisible(true);
        return;
    }
    statusBar()->showMessage(QStringLiteral("Released %1 back to PipeWire").arg(dev->description), 4000);
    m_takenOverDsdDevice.clear();
    m_takenOverDsdDeviceId.clear();
    m_takenOverDsdRestoreProfile = -1;
    m_playerBar->setReleaseDeviceVisible(false);
    // A tray-hidden window was retained solely to own this takeover and its
    // timers. Once the card is restored, return to the usual memory-saving
    // headless state.
    if (isHidden() && m_core != nullptr && !m_core->isQuitting()) {
        m_core->releaseWindow();
    }
}

bool MainWindow::canReleaseOutputDevice() const
{
    // A DSD takeover is always releasable; otherwise a bit-perfect profile holds
    // (or will hold) its configured card exclusively.
    return !m_takenOverDsdDevice.isEmpty()
        || (m_playbackProfile.mode == QStringLiteral("bit-perfect") && !m_playbackProfile.device.isEmpty());
}

void MainWindow::releaseHeldOutputDevice()
{
    // A tracked DSD takeover has its own restore-the-prior-profile path.
    if (!m_takenOverDsdDevice.isEmpty()) {
        releaseTakenOverDsdDevice();
        return;
    }
    if (m_playbackProfile.mode != QStringLiteral("bit-perfect")) {
        return;
    }
    // Hand the exclusive card back by switching the output to shared via the shared
    // transition path. Materialize the full shared profile (not just mode=shared)
    // so the persisted output has no bit-perfect leftovers — sink="alsa"/hw device
    // behind mode="shared" would be a "ghost" that keeps opening the card directly.
    const PlaybackProfile previous = m_playbackProfile;
    const PlaybackProfile next = m_playbackProfile.toSharedMode();
    applyProfileTransition(previous, next);
}

void MainWindow::releaseDsdDeviceForPcmTrack(const Track &track)
{
    // Only relevant when we hold a card off for native DSD and the now-current
    // track is ordinary PCM played through the shared graph — which can't reach a
    // card that's switched off in PipeWire. Bit-perfect plays PCM straight to the
    // ALSA device, and a DSD follow-up keeps using the takeover, so both no-op.
    if (m_takenOverDsdDevice.isEmpty()
        || isDsdTrack(track)
        || m_playbackProfile.mode == QStringLiteral("bit-perfect")) {
        return;
    }

    const QString hw = m_takenOverDsdDevice;
    const QString stableId = m_takenOverDsdDeviceId;
    const int queueIndex = m_player->queueIndex();
    const qint64 positionMs = m_playback->position();
    const bool wasPlaying = m_playback->state() == PlaybackBackend::State::Playing;

    // Hand the card back, then wait for PipeWire to rebuild its sink before
    // restarting the track — otherwise the shared sink binds to the absent device
    // and stays silent. (The just-started silent play continues until the restart.)
    releaseTakenOverDsdDevice();
    ++m_outputTransitionGeneration;
    statusBar()->showMessage(QStringLiteral("Returning the device for shared playback…"), 10000);
    waitForDeviceOwnership(hw, stableId, /*wantHeld=*/true, /*previousSinkNodeId=*/-1,
                           [this, queueIndex, positionMs, wasPlaying]() {
        if (queueIndex >= 0) {
            resumePlaybackAt(queueIndex, positionMs, wasPlaying, /*settleDelayMs=*/600);
        }
    });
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
    const QString json = m_database->setting(QStringLiteral("search.ranking"));
    if (m_searchView != nullptr) {
        m_searchView->setRankConfig(Search::RankConfig::fromJsonString(json));
    }
}

int MainWindow::idleReleaseMs() const
{
    const int seconds = std::clamp(m_state->setting(QStringLiteral("memory.idleReleaseSeconds"),
                                                    QString::number(kDefaultIdleReleaseSeconds)).toInt(),
                                   0,
                                   kMaxMemoryReleaseSeconds);
    return seconds * 1000;
}

int MainWindow::deepReleaseMs() const
{
    const int seconds = std::clamp(m_state->setting(QStringLiteral("memory.deepReleaseSeconds"),
                                                    QString::number(kDefaultDeepReleaseSeconds)).toInt(),
                                   0,
                                   kMaxMemoryReleaseSeconds);
    return seconds * 1000;
}

void MainWindow::configureSearchRanking()
{
    const QString json = m_database->setting(QStringLiteral("search.ranking"));
    const Search::RankConfig current = Search::RankConfig::fromJsonString(json);

    RankingDialog dialog(this);
    dialog.setConfig(current);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    const Search::RankConfig updated = dialog.config();
    m_database->setSetting(QStringLiteral("search.ranking"), updated.toJsonString());
    if (m_searchView != nullptr) {
        m_searchView->setRankConfig(updated);
    }
    statusBar()->showMessage(QStringLiteral("Search ranking updated"), 3000);
}

void MainWindow::configureMemoryReclaim()
{
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Memory reclaim"));
    auto *layout = new QVBoxLayout(&dialog);
    auto *form = new QFormLayout;

    auto *idleSeconds = new QSpinBox(&dialog);
    idleSeconds->setRange(0, kMaxMemoryReleaseSeconds);
    idleSeconds->setSuffix(QStringLiteral(" seconds"));
    idleSeconds->setSpecialValueText(QStringLiteral("Disabled"));
    idleSeconds->setValue(std::clamp(m_state->setting(QStringLiteral("memory.idleReleaseSeconds"),
                                                      QString::number(kDefaultIdleReleaseSeconds)).toInt(),
                                     0,
                                     kMaxMemoryReleaseSeconds));
    form->addRow(QStringLiteral("Hidden screen release:"), idleSeconds);

    auto *deepSeconds = new QSpinBox(&dialog);
    deepSeconds->setRange(0, kMaxMemoryReleaseSeconds);
    deepSeconds->setSuffix(QStringLiteral(" seconds"));
    deepSeconds->setSpecialValueText(QStringLiteral("Disabled"));
    deepSeconds->setValue(std::clamp(m_state->setting(QStringLiteral("memory.deepReleaseSeconds"),
                                                      QString::number(kDefaultDeepReleaseSeconds)).toInt(),
                                     0,
                                     kMaxMemoryReleaseSeconds));
    form->addRow(QStringLiteral("Artwork cache release:"), deepSeconds);

    layout->addLayout(form);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    m_state->setSetting(QStringLiteral("memory.idleReleaseSeconds"), QString::number(idleSeconds->value()));
    m_state->setSetting(QStringLiteral("memory.deepReleaseSeconds"), QString::number(deepSeconds->value()));
    statusBar()->showMessage(QStringLiteral("Memory reclaim settings updated"), 3000);
}

void MainWindow::configureLinkRoots()
{
    LinkRootsDialog dialog(this);
    dialog.setLinkRoots(m_database->linkRoots());
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    const QVector<LinkRoot> existing = m_database->linkRoots();
    for (const LinkRoot &root : existing) {
        if (!m_database->removeLinkRoot(root.id)) {
            QMessageBox::warning(this, QStringLiteral("Link roots"), m_database->lastError());
            return;
        }
    }

    for (const LinkRoot &root : dialog.linkRoots()) {
        LinkRoot saved = root;
        saved.id = 0;
        if (!m_database->saveLinkRoot(saved)) {
            QMessageBox::warning(this, QStringLiteral("Link roots"), m_database->lastError());
            return;
        }
    }

    statusBar()->showMessage(QStringLiteral("Link roots updated"), 3000);
}

void MainWindow::configureSourceDirectories()
{
    SourceDirectoriesDialog dialog(this);
    dialog.setScanRoots(m_database->scanRoots());
    connect(&dialog, &SourceDirectoriesDialog::scanRootsRequested, this, [this](const QVector<ScanRoot> &roots) {
        scanSourceRoots(roots);
    });
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    const QVector<ScanRoot> updated = dialog.scanRoots();
    const QVector<ScanRoot> existing = m_database->scanRoots();
    for (const ScanRoot &root : existing) {
        const bool stillPresent = std::any_of(updated.cbegin(), updated.cend(), [&root](const ScanRoot &candidate) {
            return candidate.id == root.id;
        });
        if (stillPresent) {
            continue;
        }
        if (!m_database->removeScanRoot(root.id)) {
            QMessageBox::warning(this, QStringLiteral("Source directories"), m_database->lastError());
            return;
        }
    }

    for (const ScanRoot &root : updated) {
        if (!m_database->saveScanRoot(root)) {
            QMessageBox::warning(this, QStringLiteral("Source directories"), m_database->lastError());
            return;
        }
    }

    refreshArtists();
    refreshLibraryFileExplorer();
    statusBar()->showMessage(QStringLiteral("Source directories updated"), 3000);
}

void MainWindow::findTrackFile(const Track &track)
{
    if (track.path.isEmpty()) {
        return;
    }

    const PathResolver resolver(m_database->linkRoots());
    const PathResolution resolution = resolver.resolveLocalPath(track.path, PathUse::Read);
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
}

void MainWindow::showTrackProperties(const Track &track)
{
    if (track.path.isEmpty()) {
        return;
    }
    // The source Track may be a search/queue snapshot missing promoted fields,
    // so prefer the fully-populated DB record and fall back to the passed copy.
    Track full = m_database->trackForPath(track.path);
    if (full.path.isEmpty()) {
        full = track;
    }
    const MetadataBlob::FullMetadata metadata = m_database->fullMetadata(track.path);
    auto *dialog = new TrackPropertiesDialog(full, metadata, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->show();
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
                                          QStringLiteral("Now-playing cover size (pixels, square).\nHigher is sharper but uses more cache space."),
                                          current, ArtworkSizing::kMinCoverSize, ArtworkSizing::kMaxCoverSize, 64, &ok);
    if (!ok || size == current) {
        return;
    }

    m_state->setSetting(QStringLiteral("artwork.size"), QString::number(size));
    // The album grid and Music Explorer request their own sizes; only the
    // now-playing art follows this setting.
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
}

void MainWindow::jumpToTrackInfoArtist(const QString &artistName)
{
    if (artistName.isEmpty()) {
        return;
    }
    if (m_artistSidebar->selectArtist(artistName)) {
        selectArtist(artistName);
    }
}

void MainWindow::jumpToTrackInfoAlbum(const QString &artistName, const QString &albumTitle)
{
    if (artistName.isEmpty()) {
        return;
    }
    jumpToTrackInfoArtist(artistName);
    if (!albumTitle.isEmpty() && m_selectedAlbumTitle != albumTitle) {
        selectAlbumFilter(albumTitle);
    }
}

void MainWindow::showGenreCuration()
{
    GenreCurationDialog dialog(m_database, this);
    dialog.exec();
}

void MainWindow::showRadioCustomization()
{
    RadioCustomizationDialog dialog(m_core, this);
    dialog.exec();
}

void MainWindow::showAnalysisStatus()
{
    AudioAnalysisStatusDialog dialog(m_core->featuresPath(),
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
        && m_semanticStatusFeaturesPath == m_core->featuresPath()
        && m_semanticStatusProviderPath == m_state->setting(QStringLiteral("analysis.semantic.providerPath"));
}

void MainWindow::cancelSemanticStatusRequest()
{
    ++m_semanticStatusGeneration;
    if (m_semanticStatusPathTimer != nullptr) {
        m_semanticStatusPathTimer->stop();
    }
    stopSemanticStatusProcess();
    if (auto *dialog = m_semanticStatusDialog.data()) {
        m_semanticStatusDialog = nullptr;
        dialog->reject();
        dialog->deleteLater();
    }
}

void MainWindow::stopSemanticStatusProcess()
{
    if (m_semanticStatusTimeout != nullptr) {
        m_semanticStatusTimeout->stop();
        m_semanticStatusTimeout = nullptr;
    }
    if (auto *process = m_semanticStatusProcess.data()) {
        m_semanticStatusProcess = nullptr;
        disconnect(process, nullptr, this, nullptr);
        if (process->state() == QProcess::NotRunning) {
            process->deleteLater();
        } else {
            process->setParent(QCoreApplication::instance());
            static_cast<SemanticStatusProcess *>(process)->cancel();
        }
    }
}

void MainWindow::startSemanticStatusRequest(bool forDownload)
{
    cancelSemanticStatusRequest();
    if (forDownload && m_semanticModelProcess != nullptr) {
        statusBar()->showMessage(QStringLiteral("Semantic model download is already running"), 5000);
        return;
    }
    const quint64 generation = m_semanticStatusGeneration;
    m_semanticStatusBinary = resolveMuzaitenIndexBinary();
    m_semanticStatusFeaturesPath = m_core->featuresPath();
    m_semanticStatusProviderPath = m_state->setting(QStringLiteral("analysis.semantic.providerPath"));
    if (m_semanticStatusPathTimer == nullptr) {
        m_semanticStatusPathTimer = new QTimer(this);
        m_semanticStatusPathTimer->setInterval(100);
        connect(m_semanticStatusPathTimer, &QTimer::timeout, this, [this]() {
            if (!semanticStatusRequestCurrent(m_semanticStatusGeneration)) {
                cancelSemanticStatusRequest();
                statusBar()->showMessage(QStringLiteral("Semantic provider status canceled because its path changed"), 8000);
            }
        });
    }
    m_semanticStatusPathTimer->start();
    if (m_semanticStatusBinary.isEmpty()) {
        finishSemanticStatusRequest(generation, forDownload, {},
                                    QStringLiteral("muzaiten-features was not found"));
        return;
    }

    auto *waiting = new QDialog(this);
    waiting->setObjectName(QStringLiteral("semantic.status.waiting"));
    waiting->setAttribute(Qt::WA_DeleteOnClose);
    waiting->setWindowTitle(forDownload ? QStringLiteral("Download semantic model")
                                        : QStringLiteral("Semantic provider setup"));
    auto *layout = new QVBoxLayout(waiting);
    layout->addWidget(new QLabel(QStringLiteral("Checking semantic provider status…"), waiting));
    auto *progress = new QProgressBar(waiting);
    progress->setRange(0, 0);
    layout->addWidget(progress);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, waiting);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, waiting, &QDialog::reject);
    connect(waiting, &QDialog::rejected, this, [this, waiting, generation]() {
        if (generation == m_semanticStatusGeneration) {
            if (m_semanticStatusDialog == waiting) m_semanticStatusDialog = nullptr;
            cancelSemanticStatusRequest();
            statusBar()->showMessage(QStringLiteral("Semantic provider status check canceled"), 5000);
        }
    });
    m_semanticStatusDialog = waiting;
    waiting->show();

    auto *process = new SemanticStatusProcess(this);
    process->setObjectName(QStringLiteral("semantic.status.process"));
    m_semanticStatusProcess = process;
    auto *timeout = new QTimer(process);
    timeout->setSingleShot(true);
    timeout->setInterval(45'000);
    m_semanticStatusTimeout = timeout;
    connect(timeout, &QTimer::timeout, this, [this, generation, forDownload]() {
        finishSemanticStatusRequest(generation, forDownload, {},
                                    QStringLiteral("Semantic provider status check timed out after 45 seconds"));
    });
    connect(process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this,
            [this, process, generation, forDownload](int exitCode, QProcess::ExitStatus exitStatus) {
        if (m_semanticStatusProcess != process) {
            return;
        }
        const bool success = exitStatus == QProcess::NormalExit && exitCode == 0;
        const QJsonObject semantic = success
            ? QJsonDocument::fromJson(process->readAllStandardOutput()).object()
                  .value(QStringLiteral("semantic")).toObject()
            : QJsonObject{};
        finishSemanticStatusRequest(generation, forDownload, semantic,
            success ? QString{} : QStringLiteral("Semantic provider status check failed"));
    });
    connect(process, &QProcess::errorOccurred, this,
            [this, process, generation, forDownload](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart && m_semanticStatusProcess == process) {
            finishSemanticStatusRequest(generation, forDownload, {},
                QStringLiteral("Could not start semantic provider status: %1").arg(process->errorString()));
        }
    });
    connect(process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
            process, &QObject::deleteLater);
    connect(process, &QProcess::errorOccurred, process, [process](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            process->deleteLater();
        }
    });
    process->setProgram(m_semanticStatusBinary);
    // Provider-only: setup and download must work before a first analysis
    // creates the feature store, which plain status reports as absent.
    process->setArguments({QStringLiteral("status"), QStringLiteral("--semantic-only"), QStringLiteral("--json")});
    timeout->start();
    process->start();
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
    stopSemanticStatusProcess();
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
        if (accepted && m_semanticModelProcess == nullptr) {
            startSemanticModelDownload(binary, components);
        }
    });
    m_semanticStatusDialog = box;
    box->open();
}

void MainWindow::startSemanticModelDownload(const QString &binary, const QString &components)
{
    auto *process = new QProcess(this);
    m_semanticModelProcess = process;
    process->setProgram(binary);
    process->setArguments({QStringLiteral("model"), QStringLiteral("download"),
                           QStringLiteral("--components"), components,
                           QStringLiteral("--progress=jsonl")});
    connect(process, &QProcess::readyReadStandardOutput, this, [this, process]() {
        const QList<QByteArray> lines = process->readAllStandardOutput().split('\n');
        for (const QByteArray &line : lines) {
            const QJsonObject event = QJsonDocument::fromJson(line).object();
            if (event.value(QStringLiteral("event")).toString() == QLatin1String("progress")) {
                const double completed = event.value(QStringLiteral("completed")).toDouble();
                const double total = event.value(QStringLiteral("total")).toDouble();
                statusBar()->showMessage(total > 0
                    ? QStringLiteral("Downloading semantic model… %1%").arg(completed * 100.0 / total, 0, 'f', 1)
                    : QStringLiteral("Downloading semantic model…"));
            }
        }
    });
    connect(process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
            this, [this, process](int exitCode, QProcess::ExitStatus status) {
        m_semanticModelProcess = nullptr;
        statusBar()->showMessage(status == QProcess::NormalExit && exitCode == 0
            ? QStringLiteral("Semantic model is ready")
            : QStringLiteral("Semantic model download failed: %1")
                  .arg(QString::fromUtf8(process->readAllStandardError()).trimmed()),
            10000);
        process->deleteLater();
    });
    statusBar()->showMessage(QStringLiteral("Starting semantic model download…"));
    process->start();
}

void MainWindow::showDuplicateCopies()
{
    DuplicateCopiesDialog dialog(m_database, m_core->featuresPath(), this);
    dialog.exec();
}

void MainWindow::startAudioAnalysis()
{
    if (m_audioAnalysisProcess != nullptr) {
        statusBar()->showMessage(QStringLiteral("Audio analysis is already running"), 5000);
        return;
    }
    // The launch's index run holds the writer lock for moments; a refresh
    // started meanwhile would find the store busy and fail.
    if (m_core->featureIndexMaintenanceRunning()) {
        if (!m_audioAnalysisAwaitingIndexes) {
            m_audioAnalysisAwaitingIndexes = true;
            connect(m_core, &AppCore::featureIndexMaintenanceFinished, this, [this]() {
                m_audioAnalysisAwaitingIndexes = false;
                startAudioAnalysis();
            }, Qt::SingleShotConnection);
        }
        statusBar()->showMessage(QStringLiteral("Starting audio analysis..."));
        return;
    }

    const QString binary = resolveMuzaitenIndexBinary();
    if (binary.isEmpty()) {
        statusBar()->showMessage(QStringLiteral("muzaiten-features was not found next to the app or on PATH"), 8000);
        return;
    }

    m_audioAnalysisStdout.clear();
    m_audioAnalysisStdoutBuffer.clear();
    m_audioAnalysisStderr.clear();
    m_audioAnalysisStderrBuffer.clear();
    m_audioAnalysisCancelRequested = false;
    m_audioAnalysisRunState = {};

    auto *process = new QProcess(this);
    m_audioAnalysisProcess = process;
    connect(process, &QProcess::readyReadStandardOutput, this, &MainWindow::readAudioAnalysisStdout);
    connect(process, &QProcess::readyReadStandardError, this, &MainWindow::readAudioAnalysisStderr);
    connect(process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
            this, &MainWindow::finishAudioAnalysis);
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (process != m_audioAnalysisProcess || error != QProcess::FailedToStart) {
            return;
        }
        const QString detail = process->errorString();
        m_audioAnalysisProcess = nullptr;
        m_audioAnalysisRunState = {};
        m_audioAnalysisRestartPending = false;
        m_playerBar->setAudioAnalysisRunStatus(false, QString());
        process->deleteLater();
        statusBar()->showMessage(QStringLiteral("Audio analysis failed to start: %1").arg(detail), 10000);
    });

    process->setProgram(binary);
    static const char *const analysisPowerNames[3] = {"background", "balanced", "turbo"};
    static const char *const analysisPowerLabels[3] = {"Background", "Balanced", "Turbo"};
    const int analysisPower = analysisPowerSetting();
    const int boundedAnalysisPower = std::clamp(analysisPower, 0, 2);
    process->setArguments({
        QStringLiteral("refresh"),
        QStringLiteral("--library"),
        databasePath(),
        QStringLiteral("--features"),
        m_core->featuresPath(),
        QStringLiteral("--power"),
        QString::fromLatin1(analysisPowerNames[boundedAnalysisPower]),
        QStringLiteral("--progress=jsonl"),
    });

    m_audioAnalysisRunState.running = true;
    m_audioAnalysisRunState.phase = AudioAnalysisData::LiveStatus::Phase::AnalyzingFiles;
    m_audioAnalysisRunState.power = QString::fromLatin1(analysisPowerLabels[boundedAnalysisPower]);
    m_audioAnalysisRunClock.start();

    m_playerBar->setAudioAnalysisRunStatus(true, QStringLiteral("Analyzing…"));
    statusBar()->showMessage(QStringLiteral("Starting audio analysis..."));
    process->start();
}

void MainWindow::cancelAudioAnalysis()
{
    if (m_audioAnalysisProcess == nullptr) {
        return;
    }
    QProcess *process = m_audioAnalysisProcess;
    m_audioAnalysisCancelRequested = true;
    m_playerBar->setAudioAnalysisRunStatus(true, QStringLiteral("Stopping analysis..."));
    if (!m_audioAnalysisRestartPending) {
        statusBar()->showMessage(QStringLiteral("Stopping audio analysis..."), 4000);
    }
    process->terminate();
    // Feature fill is serial per representative: a long decode can legitimately
    // take far longer than the file-phase 3s backstop. Use a long phase-aware
    // grace so SIGTERM can produce canceled=true before SIGKILL.
    constexpr int kFilePhaseKillGraceMs = 3000;
    constexpr int kFeaturesPhaseKillGraceMs = 120000;
    const int killGraceMs =
        m_audioAnalysisRunState.phase == AudioAnalysisData::LiveStatus::Phase::WritingFeatures
            ? kFeaturesPhaseKillGraceMs
            : kFilePhaseKillGraceMs;
    QTimer::singleShot(killGraceMs, this, [this, process]() {
        if (m_audioAnalysisProcess == process && process->state() != QProcess::NotRunning) {
            process->kill();
        }
    });
}

void MainWindow::readAudioAnalysisStdout()
{
    if (m_audioAnalysisProcess != nullptr) {
        const QByteArray chunk = m_audioAnalysisProcess->readAllStandardOutput();
        m_audioAnalysisStdout.append(chunk);
        m_audioAnalysisStdoutBuffer.append(chunk);
        for (qsizetype newline = m_audioAnalysisStdoutBuffer.indexOf('\n'); newline >= 0;
             newline = m_audioAnalysisStdoutBuffer.indexOf('\n')) {
            const QByteArray line = m_audioAnalysisStdoutBuffer.left(newline);
            m_audioAnalysisStdoutBuffer.remove(0, newline + 1);
            handleAudioAnalysisProgressLine(QString::fromUtf8(line).trimmed());
        }
    }
}

void MainWindow::readAudioAnalysisStderr()
{
    if (m_audioAnalysisProcess == nullptr) {
        return;
    }
    m_audioAnalysisStderrBuffer.append(m_audioAnalysisProcess->readAllStandardError());
    qsizetype newline = -1;
    while ((newline = m_audioAnalysisStderrBuffer.indexOf('\n')) >= 0) {
        const QByteArray line = m_audioAnalysisStderrBuffer.left(newline);
        m_audioAnalysisStderrBuffer.remove(0, newline + 1);
        handleAudioAnalysisProgressLine(QString::fromUtf8(line).trimmed());
    }
}

void MainWindow::finishAudioAnalysis(int exitCode, QProcess::ExitStatus exitStatus)
{
    QProcess *process = m_audioAnalysisProcess;
    if (process == nullptr) {
        return;
    }

    readAudioAnalysisStdout();
    readAudioAnalysisStderr();
    if (!m_audioAnalysisStderrBuffer.isEmpty()) {
        handleAudioAnalysisProgressLine(QString::fromUtf8(m_audioAnalysisStderrBuffer).trimmed());
        m_audioAnalysisStderrBuffer.clear();
    }

    m_audioAnalysisProcess = nullptr;
    m_playerBar->setAudioAnalysisRunStatus(false, QString());

    // A power change mid-run stops the scan and restarts it below; only a
    // user-requested stop earns the "run again to resume" message.
    const bool restartRequested = m_audioAnalysisRestartPending && m_audioAnalysisCancelRequested;
    m_audioAnalysisRestartPending = false;

    if (m_audioAnalysisCancelRequested) {
        if (!restartRequested) {
            statusBar()->showMessage(
                QStringLiteral("Audio analysis stopped: completed work is saved; run again to resume"), 8000);
        }
    } else if (exitStatus != QProcess::NormalExit || exitCode != 0) {
        QString detail = QString::fromUtf8(m_audioAnalysisStderr).trimmed();
        if (detail.isEmpty()) {
            detail = process->errorString();
        }
        if (detail.isEmpty()) {
            detail = QStringLiteral("exit code %1").arg(exitCode);
        }
        statusBar()->showMessage(QStringLiteral("Audio analysis failed: %1").arg(detail.left(240)), 10000);
    } else {
        const QList<QByteArray> lines = m_audioAnalysisStdout.trimmed().split('\n');
        QJsonParseError parseError;
        const QJsonDocument document = lines.isEmpty()
            ? QJsonDocument()
            : QJsonDocument::fromJson(lines.last(), &parseError);
        if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
            statusBar()->showMessage(QStringLiteral("Audio analysis finished but returned invalid JSON: %1")
                                         .arg(parseError.errorString()),
                                     10000);
        } else {
            const QJsonObject terminal = document.object();
            const QJsonObject object = terminal.value(QStringLiteral("result")).toObject();
            if (object.value(QStringLiteral("canceled")).toBool()) {
                statusBar()->showMessage(
                    QStringLiteral("Audio analysis stopped: completed work is saved; run again to resume"), 8000);
            } else {
                const int featuresWritten = object.value(QStringLiteral("features_written")).toInt(-1);
                statusBar()->showMessage(
                    AudioAnalysisData::finalSummary(object.value(QStringLiteral("scanned")).toInt(),
                                                    object.value(QStringLiteral("skipped")).toInt(),
                                                    object.value(QStringLiteral("failed")).toInt(),
                                                    object.value(QStringLiteral("groups")).toInt(),
                                                    object.value(QStringLiteral("elapsed_secs")).toDouble(),
                                                    featuresWritten),
                    10000);
            }
        }
    }

    m_audioAnalysisStdout.clear();
    m_audioAnalysisStdoutBuffer.clear();
    m_audioAnalysisStderr.clear();
    m_audioAnalysisStderrBuffer.clear();
    m_audioAnalysisCancelRequested = false;
    // Full reset (not just running=false) so a reopened status dialog shows
    // Idle instead of the last run's frozen phase and counters.
    m_audioAnalysisRunState = {};
    process->deleteLater();

    if (restartRequested) {
        startAudioAnalysis();
    }
}

void MainWindow::handleAudioAnalysisProgressLine(const QString &line)
{
    if (line.isEmpty()) {
        return;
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
            // The JSONL protocol carries no elapsed field; the run clock is
            // the only truthful source across native and provider phases.
            if (m_audioAnalysisRunClock.isValid()) {
                m_audioAnalysisRunState.elapsedSecs =
                    static_cast<double>(m_audioAnalysisRunClock.elapsed()) / 1000.0;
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
            return;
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
            return;
        }
        if (kind == QLatin1String("result")) {
            return;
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
        return;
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
        return;
    }
    m_audioAnalysisStderr.append(line.toUtf8());
    m_audioAnalysisStderr.append('\n');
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
    QString startPath = m_database->setting(QStringLiteral("mpd.configPath"));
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

    m_database->setSetting(QStringLiteral("mpd.configPath"), path);
    m_database->setSetting(QStringLiteral("mpd.musicDirectory"), config.musicDirectory);
    m_database->setSetting(QStringLiteral("mpd.playlistDirectory"), config.playlistDirectory);
    statusBar()->showMessage(QStringLiteral("MPD music directory: %1").arg(config.musicDirectory), 5000);
}

void MainWindow::importMpdLibraryMetadata()
{
    if (m_mpdImportThread != nullptr) {
        statusBar()->showMessage(QStringLiteral("MPD import is already running"), 5000);
        return;
    }

    const QString musicDirectory = mpdMusicDirectory();
    if (musicDirectory.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("MPD import"), QStringLiteral("Configure an MPD source first."));
        return;
    }

    const QString host = m_database->setting(QStringLiteral("mpd.host"), QStringLiteral("127.0.0.1"));
    const quint16 port = static_cast<quint16>(m_database->setting(QStringLiteral("mpd.port"), QStringLiteral("6600")).toUShort());
    const QString configPath = m_database->setting(QStringLiteral("mpd.configPath"));

    m_mpdImportThread = new QThread(this);
    m_mpdImportWorker = new MpdImportWorker(databasePath(), configPath, musicDirectory, host, port, 5000);
    m_mpdImportWorker->moveToThread(m_mpdImportThread);

    connect(m_mpdImportThread, &QThread::started, m_mpdImportWorker, &MpdImportWorker::run);
    connect(m_mpdImportWorker, &MpdImportWorker::progress, this, [this](int imported, int total) {
        statusBar()->showMessage(QStringLiteral("Importing MPD metadata: %1 / %2 tracks").arg(imported).arg(total));
    });
    connect(m_mpdImportWorker, &MpdImportWorker::finished, this, [this](int imported, const QString &error) {
        if (!error.isEmpty()) {
            QMessageBox::warning(this, QStringLiteral("MPD import"), error);
        } else {
            statusBar()->showMessage(QStringLiteral("Imported %1 MPD tracks").arg(imported), 10000);
            const qint64 mpdSourceId = m_database->mpdSourceId();
            m_artistSidebar->setMpdAvailable(mpdSourceId > 0);
            if (m_librarySource == LibrarySource::Mpd) {
                refreshArtists();
            }
            // Rebuild the search index to include the newly imported MPD tracks.
            if (m_searchView != nullptr) {
                m_searchView->invalidateIndex(databasePath());
            }
        }
        m_mpdImportThread->quit();
    });
    connect(m_mpdImportWorker, &MpdImportWorker::finished, m_mpdImportWorker, &QObject::deleteLater);
    connect(m_mpdImportThread, &QThread::finished, m_mpdImportThread, &QObject::deleteLater);
    connect(m_mpdImportThread, &QThread::finished, this, [this]() {
        m_mpdImportThread = nullptr;
        m_mpdImportWorker = nullptr;
    });

    statusBar()->showMessage(QStringLiteral("Starting MPD import from %1:%2").arg(host).arg(port));
    m_mpdImportThread->start();
}

void MainWindow::onLibrarySourceChanged(int index)
{
    rememberCurrentSourceSelection();
    m_librarySource = (index == 1) ? LibrarySource::Mpd : LibrarySource::Local;

    if (m_librarySource == LibrarySource::Mpd && m_database->mpdSourceId() <= 0) {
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
    QString musicDirectory = m_database->setting(QStringLiteral("mpd.musicDirectory"));
    if (!musicDirectory.isEmpty()) {
        return musicDirectory;
    }

    const QString configPath = m_database->setting(QStringLiteral("mpd.configPath"));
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

void MainWindow::configureListenBrainz()
{
    const ScrobbleDestinationSet destinations = m_core->scrobbleDestinations();

    m_listenBrainzHub->configure(
        destinations,
        [this](const QString &destinationId) {
            QString token = m_database->setting(ScrobbleDestinationConfig::tokenSettingKey(destinationId));
            if (token.isEmpty() && destinationId == ScrobbleDestinationConfig::listenBrainzId()) {
                token = QString::fromLocal8Bit(qgetenv("LISTENBRAINZ_TOKEN")).trimmed();
            }
            return token;
        },
        !scrobbleOffline(), listenHistoryPath());
    if (const Track track = m_player->currentTrack(); !track.path.isEmpty()) {
        // Queued behind the configure() above, so a destination that was just
        // enabled has its credentials before it is told what is playing.
        m_listenBrainzHub->adoptCurrentTrack(track, m_playback->state() == PlaybackBackend::State::Playing);
    }
}

void MainWindow::manageScrobblers() { showScrobblingDialog(ScrobblingDialog::Tab::Scrobblers); }

void MainWindow::showListeningHistory() { showScrobblingDialog(ScrobblingDialog::Tab::History); }

void MainWindow::showScrobblingDialog(ScrobblingDialog::Tab tab)
{
    ScrobblersPanel::Callbacks callbacks;
    callbacks.readToken = [this](const QString &id) {
        return m_database->setting(ScrobbleDestinationConfig::tokenSettingKey(id));
    };
    callbacks.writeToken = [this](const QString &id, const QString &token) {
        const QString key = ScrobbleDestinationConfig::tokenSettingKey(id);
        if (key.isEmpty()) {
            return;
        }
        m_database->setSetting(key, token);
    };
    callbacks.removeToken = [this](const QString &id) {
        const QString key = ScrobbleDestinationConfig::tokenSettingKey(id);
        if (key.isEmpty()) {
            return;
        }
        // Blanking the value would leave a row keyed by a destination that no
        // longer exists, holding a credential the user asked to be rid of.
        m_database->removeSetting(key);
    };
    callbacks.lastFmConfigured = [this]() {
        return !m_database->setting(QStringLiteral("lastfm.sessionKey")).isEmpty();
    };
    callbacks.testDestination = [this](const QString &id, quint64 requestId, const QString &apiRoot,
                                      const QString &token) {
        m_listenBrainzHub->validateToken(id, requestId, apiRoot, token);
    };
    callbacks.saveDestinations = [this](const ScrobbleDestinationSet &destinations) {
        m_core->setScrobbleDestinations(destinations);
    };
    callbacks.readOffline = [this]() { return scrobbleOffline(); };
    callbacks.writeOffline = [this](bool offline) {
        setScrobbleOffline(offline);
        // The same switch lives in the Scrobblers menu; keep the two in step.
        m_playerBar->setScrobbleOffline(offline);
    };
    callbacks.openLastFmSettings = [this]() { showLastFmSettings(); };

    const ScrobbleDestinationSet destinations = m_core->scrobbleDestinations();
    auto *scrobblers = new ScrobblersPanel(destinations, m_listenHistory, callbacks);
    auto *history = new ListeningHistoryPanel(m_listenHistory, destinations);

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
                const int removed = m_core->forgetTrackBehaviorForSong(track.path, includeImportedListens);
                const QString title = track.title.trimmed().isEmpty() ? track.filename : track.title.trimmed();
                statusBar()->showMessage(QStringLiteral("Forgot %1 listening behavior rows for \"%2\"").arg(removed).arg(title),
                                         5000);
            });

    // Last.fm can enable or disable itself from its own settings while this
    // window is open; the panel has to hear about it or its next save writes
    // the state back.
    m_openScrobblersPanel = scrobblers;
    // Saved and applied together: while the two disagree, anything delivered in
    // between goes out under credentials the destination has stopped using and
    // is recorded as sent. Fields commit when they are left, so this is one
    // apply per completed edit rather than one per keystroke.
    connect(scrobblers, &ScrobblersPanel::applyRequested, this, [this]() {
        configureListenBrainz();
        configureLastFm();
    });
    ScrobblingDialog dialog(scrobblers, history, this);
    dialog.showTab(tab);
    // Test results come back from the worker thread; route them to the panel
    // for as long as the window is open.
    const auto connection = connect(m_listenBrainzHub, &ListenBrainzHub::tokenValidated, scrobblers,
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
    ScrobbleDestinationSet destinations = m_core->scrobbleDestinations();
    if (!destinations.setEnabled(destinationId, enabled)) {
        return;
    }
    m_core->setScrobbleDestinations(destinations);
    if (m_openScrobblersPanel != nullptr) {
        m_openScrobblersPanel->adoptEnabledState(destinationId, enabled);
    }
}

void MainWindow::triggerScrobbleUpload(const QString &service)
{
    ScrobbleUploadDispatcher::dispatch(
        m_core->scrobbleDestinations(), service,
        [this]() { QMetaObject::invokeMethod(m_lastFmScrobbler, "uploadBacklog", Qt::QueuedConnection); },
        [this](const QString &destinationId) { m_listenBrainzHub->uploadBacklog(destinationId); });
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
    const AppCore::BackfillStatus status = m_core->backfillStatus();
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

    bool lbResumable = false;
    if (m_listenHistory != nullptr && m_listenHistory->isOpen()) {
        const QString cursor = m_listenHistory->metaValue(ScrobbleBackfill::OldestTsMetaKey);
        const QString canceled = m_listenHistory->metaValue(ScrobbleBackfill::CanceledMetaKey);
        lbResumable = !cursor.isEmpty() && canceled.isEmpty();
    }

    m_playerBar->setBackfillStatus(status.running, text, lbResumable);
}

bool MainWindow::scrobbleOffline() const
{
    return m_core->scrobbleOffline();
}

QString MainWindow::listenHistoryPath() const
{
    // History is durable, user-owned data like the library itself, so it lives
    // in the data dir rather than the (resettable) state dir.
    return QDir(AppPaths::dataDir()).filePath(QStringLiteral("history.sqlite"));
}

void MainWindow::setScrobbleOffline(bool offline)
{
    m_database->setSetting(QStringLiteral("scrobble.offline"), offline ? QStringLiteral("true") : QStringLiteral("false"));
    // Reconfigure both services; leaving offline mode flushes the backlog and
    // re-announces the current track, so the services reflect what is playing
    // now instead of waiting for the next one.
    configureListenBrainz();
    configureLastFm();
    statusBar()->showMessage(offline ? QStringLiteral("Scrobble uploads paused, listens are buffered locally")
                                     : QStringLiteral("Scrobble uploads resumed, sending buffered listens"),
                             5000);
}



QString MainWindow::lastFmApiKey() const
{
    QString apiKey = m_database->setting(QStringLiteral("lastfm.apiKey")).trimmed();
    if (apiKey.isEmpty()) {
        apiKey = QString::fromLocal8Bit(qgetenv("LASTFM_API_KEY")).trimmed();
    }
    if (apiKey.isEmpty()) {
        apiKey = QString::fromStdString(LastFmCredentials::defaultApiKey()).trimmed();
    }
    return apiKey;
}

QString MainWindow::lastFmSharedSecret() const
{
    QString secret = m_database->setting(QStringLiteral("lastfm.sharedSecret")).trimmed();
    if (secret.isEmpty()) {
        secret = QString::fromLocal8Bit(qgetenv("LASTFM_SHARED_SECRET")).trimmed();
    }
    if (secret.isEmpty()) {
        secret = QString::fromStdString(LastFmCredentials::defaultSharedSecret()).trimmed();
    }
    return secret;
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

void MainWindow::configureLastFm()
{
    const ScrobbleDestinationSet destinations = m_core->scrobbleDestinations();
    const ScrobbleDestination *lastFm = destinations.find(ScrobbleDestinationConfig::lastFmId());
    const bool enabled = lastFm != nullptr && lastFm->enabled;
    const QString sessionKey = m_database->setting(QStringLiteral("lastfm.sessionKey"));

    QMetaObject::invokeMethod(m_lastFmScrobbler,
                              "configure",
                              Qt::QueuedConnection,
                              Q_ARG(bool, enabled),
                              Q_ARG(bool, !scrobbleOffline()),
                              Q_ARG(QString, lastFmApiKey()),
                              Q_ARG(QString, lastFmSharedSecret()),
                              Q_ARG(QString, sessionKey),
                              Q_ARG(QString, listenHistoryPath()));
    if (const Track track = m_player->currentTrack(); !track.path.isEmpty()) {
        QMetaObject::invokeMethod(m_lastFmScrobbler, "adoptCurrentTrack", Qt::QueuedConnection, Q_ARG(Track, track),
                                  Q_ARG(bool, m_playback->state() == PlaybackBackend::State::Playing));
    }
}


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

    // --- Credentials drawer ---
    // Collapsed by default when build/env defaults supply both key and secret;
    // expanded otherwise so users who must supply their own see the fields.
    const bool hasDefaults = hasDefaultLastFmCredentials();
    const QString keyPlaceholder = hasDefaults
        ? QStringLiteral("Using built-in default (leave blank)")
        : QStringLiteral("Required: your Last.fm API key");
    const QString secretPlaceholder = hasDefaults
        ? QStringLiteral("Using built-in default (leave blank)")
        : QStringLiteral("Required: your Last.fm shared secret");

    auto *drawerToggle = new QToolButton(&dialog);
    drawerToggle->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    drawerToggle->setText(QStringLiteral("API credentials"));
    drawerToggle->setCheckable(true);
    drawerToggle->setChecked(!hasDefaults);
    drawerToggle->setArrowType(drawerToggle->isChecked() ? Qt::DownArrow : Qt::RightArrow);
    layout->addWidget(drawerToggle);

    auto *credWidget = new QWidget(&dialog);
    auto *form = new QFormLayout(credWidget);
    form->setContentsMargins(16, 0, 0, 0);
    auto *apiKey = new QLineEdit(m_database->setting(QStringLiteral("lastfm.apiKey")), credWidget);
    auto *sharedSecret = new QLineEdit(m_database->setting(QStringLiteral("lastfm.sharedSecret")), credWidget);
    apiKey->setPlaceholderText(keyPlaceholder);
    sharedSecret->setPlaceholderText(secretPlaceholder);
    sharedSecret->setEchoMode(QLineEdit::Password);
    form->addRow(QStringLiteral("API key"), apiKey);
    form->addRow(QStringLiteral("Shared secret"), sharedSecret);
    credWidget->setVisible(!hasDefaults);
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

    // --- refreshStatus: updates label and button label based on current DB state ---
    const auto refreshStatus = [this, status, actionButton, state]() {
        const QString username = m_database->setting(QStringLiteral("lastfm.username"));
        const bool connected = !m_database->setting(QStringLiteral("lastfm.sessionKey")).isEmpty();
        state->confirming = false;
        state->confirmTimer->stop();
        if (connected) {
            const QString text = username.isEmpty()
                ? QStringLiteral("Connected to Last.fm")
                : QStringLiteral("Connected as %1").arg(username);
            status->setText(text);
            status->setStyleSheet(QStringLiteral("font-weight: 600; color: #2e9e3f;"));
            actionButton->setText(QStringLiteral("Log out"));
            actionButton->setEnabled(true);
        } else {
            status->setText(QStringLiteral("Not connected"));
            status->setStyleSheet(QString());
            actionButton->setText(QStringLiteral("Log in to Last.fm"));
            actionButton->setEnabled(true);
        }
    };
    refreshStatus();

    // --- Persist credentials from the drawer fields ---
    const auto persistCredentials = [this, apiKey, sharedSecret]() {
        m_database->setSetting(QStringLiteral("lastfm.apiKey"), apiKey->text().trimmed());
        m_database->setSetting(QStringLiteral("lastfm.sharedSecret"), sharedSecret->text().trimmed());
        configureLastFm();
    };

    // --- Logout helper (shared by button click and confirm-timer path) ---
    const auto doLogout = [this, refreshStatus]() {
        QMetaObject::invokeMethod(m_lastFmScrobbler, "cancelAuthentication", Qt::QueuedConnection);
        m_database->removeSetting(QStringLiteral("lastfm.sessionKey"));
        m_database->removeSetting(QStringLiteral("lastfm.username"));
        setScrobbleDestinationEnabled(ScrobbleDestinationConfig::lastFmId(), false);
        configureLastFm();
        refreshStatus();
    };

    // Confirm-timeout: revert "Click again to log out" back to "Log out"
    connect(state->confirmTimer, &QTimer::timeout, &dialog, [actionButton, state]() {
        state->confirming = false;
        actionButton->setText(QStringLiteral("Log out"));
    });

    // --- Single button handler ---
    connect(actionButton, &QPushButton::clicked, &dialog,
            [this, &dialog, persistCredentials, doLogout, actionButton, status, state]() {
        const bool connected = !m_database->setting(QStringLiteral("lastfm.sessionKey")).isEmpty();

        if (!connected) {
            // Login path
            persistCredentials();
            const QString key = lastFmApiKey();
            const QString secret = lastFmSharedSecret();
            if (key.isEmpty() || secret.isEmpty()) {
                QMessageBox::warning(&dialog, QStringLiteral("Last.fm"),
                                     QStringLiteral("Enter a Last.fm API key and shared secret first."));
                return;
            }
            actionButton->setEnabled(false);
            status->setText(QStringLiteral("Waiting for browser authorization…"));
            status->setStyleSheet(QString());
            QMetaObject::invokeMethod(m_lastFmScrobbler,
                                      "startAuthentication",
                                      Qt::QueuedConnection,
                                      Q_ARG(QString, key),
                                      Q_ARG(QString, secret));
        } else if (!state->confirming) {
            // First logout click → enter confirm state
            state->confirming = true;
            actionButton->setText(QStringLiteral("Click again to log out"));
            state->confirmTimer->start();
        } else {
            // Second click within window → commit logout
            state->confirmTimer->stop();
            doLogout();
        }
    });

    // Auth runs on a worker thread; exec() keeps the event loop running, so
    // these queued signals update the open dialog live. Scoped to the dialog
    // so the connections drop when it closes.
    connect(m_lastFmScrobbler, &LastFmScrobbler::authenticationSucceeded, &dialog,
            [refreshStatus](const QString &, const QString &) {
                refreshStatus();
            });
    connect(m_lastFmScrobbler, &LastFmScrobbler::authenticationFailed, &dialog,
            [status, actionButton](const QString &message) {
                status->setText(QStringLiteral("Not connected: %1").arg(message));
                status->setStyleSheet(QString());
                actionButton->setEnabled(true);
                actionButton->setText(QStringLiteral("Log in to Last.fm"));
            });

    dialog.exec();
    persistCredentials();
    QMetaObject::invokeMethod(m_lastFmScrobbler, "cancelAuthentication", Qt::QueuedConnection);
}

void MainWindow::presentNowPlaying(const Track &track)
{
    const QString title = track.title.isEmpty() ? track.filename : track.title;
    QString subtitle = QStringLiteral("%1 - %2").arg(track.artistName, track.albumTitle);
    const QString year = track.date.left(4);
    bool isNumericYear = false;
    const int yearValue = year.toInt(&isNumericYear);
    if (isNumericYear && yearValue > 0) {
        subtitle += QStringLiteral(" (%1)").arg(year);
    }
    m_playerBar->setTrackInfo(title, subtitle, track.effectiveRating0To100);
    m_rightSidebar->setTrackInfo(track);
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
    if (notifyScrobbler) {
        const QString title = track.title.isEmpty() ? track.filename : track.title;
        statusBar()->showMessage(QStringLiteral("Playing %1").arg(title), 3000);
    }
}

// In-place metadata/rating refresh of the current track: update displays
// without resetting the position readout or scrobble state.
void MainWindow::presentCurrentTrackUpdate(const Track &track)
{
    updateCurrentAlbumArt();
    presentNowPlaying(track);
}

void MainWindow::clearPresentedTrack()
{
    m_playerBar->setTrackText({});
    m_playerBar->setAlbumArt(QString());
    m_rightSidebar->setTrackInfo({});
    refreshPlaylistNowPlaying();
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
    scheduleQueueStateSave();
}

void MainWindow::appendAndPlayTrack(const Track &track)
{
    m_player->appendAndPlay(track);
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

void MainWindow::moveQueueRows(const QVector<int> &rows, int destinationRow)
{
    m_player->moveRows(rows, destinationRow);
}

void MainWindow::removeQueueRows(const QVector<int> &rows)
{
    m_core->recordUserQueueRemovals(rows);
    m_player->removeRows(rows);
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

void MainWindow::startRadioFromSeeds(const QStringList &paths)
{
    if (paths.isEmpty() || m_database == nullptr) {
        return;
    }

    QStringList libraryPaths;
    QSet<QString> seenPaths;
    for (const QString &path : paths) {
        if (path.isEmpty()) {
            continue;
        }
        const Track track = m_database->trackForPath(path);
        if (track.path.isEmpty() || seenPaths.contains(track.path)) {
            continue;
        }
        seenPaths.insert(track.path);
        libraryPaths.push_back(track.path);
    }
    const QString missingMessage = paths.size() == 1
        ? QStringLiteral("Start Radio: that track is not in the library")
        : QStringLiteral("Start Radio: none of these tracks are in the library");
    if (libraryPaths.isEmpty()) {
        statusBar()->showMessage(missingMessage, 4000);
        return;
    }

    // Capture before the queue is replaced, then publish the snapshot only if
    // the radio start commits successfully.
    const QJsonObject previous = m_queueSnapshotStore->captureCurrentQueueSnapshot(QStringLiteral("radio"));
    if (!m_core->startRadio(libraryPaths)) {
        statusBar()->showMessage(missingMessage, 4000);
    } else {
        m_queueSnapshotStore->pushQueueSnapshotToBacklog(previous);
    }
}

void MainWindow::startRadioFromSeed(const QString &path)
{
    startRadioFromSeeds(QStringList{path});
}

void MainWindow::startArtistRadio(const QString &artistName)
{
    const QString trimmedArtist = artistName.trimmed();
    if (trimmedArtist.isEmpty()) {
        return;
    }
    const QString notFound = QStringLiteral("Start Artist Radio: artist not found in library");
    if (!m_core->startArtistRadio(trimmedArtist, radioStartHooks(notFound))) {
        statusBar()->showMessage(notFound, 4000);
    }
}

AppCore::RadioStartHooks MainWindow::radioStartHooks(const QString &unavailableMessage)
{
    // The start replaces the queue only once its preparation succeeds, so the
    // snapshot is taken then: it holds the queue the start actually replaced.
    AppCore::RadioStartHooks hooks;
    const QPointer<MainWindow> window(this);
    hooks.beforeQueueReplaced = [window]() {
        if (window) {
            window->m_queueSnapshotStore->pushQueueSnapshotToBacklog(
                window->m_queueSnapshotStore->captureCurrentQueueSnapshot(QStringLiteral("radio")));
        }
    };
    hooks.finished = [window, unavailableMessage](AppCore::RadioStartOutcome outcome) {
        if (window && outcome == AppCore::RadioStartOutcome::Unavailable) {
            window->statusBar()->showMessage(unavailableMessage, 4000);
        }
    };
    return hooks;
}

void MainWindow::applyTrackFlag(const Track &track, const QString &flag, bool on)
{
    if (track.path.isEmpty()) {
        return;
    }
    if (!m_core->setTrackFlagForSong(track.path, flag, on)) {
        statusBar()->showMessage(QStringLiteral("Could not update taste control"), 4000);
        return;
    }

    const QString label = flag == QStringLiteral("never_radio")
        ? QStringLiteral("Never play on radio")
        : QStringLiteral("Don't learn from this");
    const QString title = track.title.trimmed().isEmpty() ? track.filename : track.title.trimmed();
    statusBar()->showMessage(QStringLiteral("%1 %2 for \"%3\"")
                                 .arg(label, on ? QStringLiteral("enabled") : QStringLiteral("disabled"), title),
                             4000);
}

void MainWindow::startMix(const QString &mode)
{
    const QString empty = QStringLiteral("Not enough listening data for this mix yet");
    if (!m_core->startMix(mode, radioStartHooks(empty))) {
        statusBar()->showMessage(empty, 4000);
    }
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
        m_queueStore->updateTrack(row, m_player->queue().at(row));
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
    if (m_queueScreen != nullptr) m_queueScreen->setQueueIsPlaylistSourced(playlistSourced);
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
    // PlayerCore already clamped its indices and re-prepared the gapless
    // "next" track; push every derived view of the queue in lock-step.
    m_queueStore->setSnapshot(m_player->queue(), m_player->queueIndex(),
                              m_player->queueIndex() + 1, m_player->playNextInsertIndex());
    refreshPlayNextRange();
    if (m_panelSearch != nullptr) {
        m_panelSearch->refreshPanel(MainPanelId::Queue);
    }
    refreshQueueSourceDependentUi();
    scheduleQueueStateSave();
}

void MainWindow::syncPlaylistBackedQueue(qint64 playlistId)
{
    if (!queueIsPlaylistSourced() || playlistId != m_queueSnapshotStore->sourcePlaylistId() || m_playlistDb == nullptr) {
        return;
    }
    QVector<Track> tracks;
    for (const PlaylistItem &item : m_playlistDb->items(playlistId)) {
        if (item.trackPath.isEmpty()
            || (item.status != PlaylistItemStatus::Matched && item.status != PlaylistItemStatus::Approximate)) {
            continue;
        }
        const Track track = m_database->trackForPath(item.trackPath);
        if (!track.path.isEmpty()) {
            tracks.push_back(track);
        }
    }
    const QString currentPath = m_player->currentTrack().path;
    int currentIndex = -1;
    for (int i = 0; i < tracks.size(); ++i) {
        if (tracks.at(i).path == currentPath) {
            currentIndex = i;
            break;
        }
    }
    m_player->resetQueue(tracks, currentIndex);
    m_player->prepareNext();
    m_queueStore->setSnapshot(m_player->queue(), m_player->queueIndex(),
                              m_player->queueIndex() + 1, m_player->playNextInsertIndex());
    refreshPlayNextRange();
    refreshPlaylistNowPlaying();
    if (m_panelSearch != nullptr) {
        m_panelSearch->refreshPanel(MainPanelId::Queue);
    }
    scheduleQueueStateSave();
}

void MainWindow::playAlbumNow(const QString &albumTitle)
{
    playAlbumsNow(albumTitle.isEmpty() ? QStringList() : QStringList{albumTitle});
}

void MainWindow::playAlbumsNow(const QStringList &albumTitles)
{
    if (m_currentArtist.isEmpty() || albumTitles.isEmpty()) {
        return;
    }

    QVector<Track> tracks;
    for (const QString &albumTitle : albumTitles) {
        if (albumTitle.isEmpty()) {
            continue;
        }
        const QVector<Track> albumTracks = m_librarySource == LibrarySource::Mpd
            ? m_database->mpdTracksForArtist(m_currentArtist, mpdMusicDirectory(), albumTitle)
            : m_database->tracksForArtist(m_currentArtist, albumTitle);
        tracks += albumTracks;
    }
    if (tracks.isEmpty()) {
        return;
    }

    const int startIndex = static_cast<int>(m_player->queue().size());
    addTracksToQueue(tracks);
    playQueueIndex(startIndex);
}

void MainWindow::playAlbumsReplacingQueue(const QStringList &albumTitles)
{
    if (m_currentArtist.isEmpty() || albumTitles.isEmpty()) {
        return;
    }
    QVector<Track> tracks;
    for (const QString &albumTitle : albumTitles) {
        if (albumTitle.isEmpty()) {
            continue;
        }
        tracks += m_librarySource == LibrarySource::Mpd
            ? m_database->mpdTracksForArtist(m_currentArtist, mpdMusicDirectory(), albumTitle)
            : m_database->tracksForArtist(m_currentArtist, albumTitle);
    }
    const QString sourceName = albumTitles.size() == 1
        ? QStringLiteral("%1 - %2").arg(m_currentArtist, albumTitles.first())
        : QStringLiteral("%1 albums by %2").arg(albumTitles.size()).arg(m_currentArtist);
    replaceQueueWithTracks(tracks, 0, QStringLiteral("album"), 0, sourceName);
}

void MainWindow::playArtistReplacingQueue(const QString &artistName)
{
    const QVector<Track> tracks = tracksForArtistName(artistName);
    replaceQueueWithTracks(tracks, 0, QStringLiteral("artist"), 0, artistName);
}

void MainWindow::addArtistToQueue(const QString &artistName)
{
    enqueueTracksFromMenu(tracksForArtistName(artistName), QueueAddMode::Append, false);
}

void MainWindow::startRadioFromAlbum(const QString &albumTitle)
{
    const QVector<Track> tracks = tracksForAlbumTitle(albumTitle);
    if (!tracks.isEmpty()) {
        startRadioFromSeed(tracks.first().path);
    }
}

QVector<Track> MainWindow::tracksForAlbumTitle(const QString &albumTitle) const
{
    if (m_currentArtist.isEmpty() || albumTitle.isEmpty()) {
        return {};
    }
    return m_librarySource == LibrarySource::Mpd
        ? m_database->mpdTracksForArtist(m_currentArtist, mpdMusicDirectory(), albumTitle)
        : m_database->tracksForArtist(m_currentArtist, albumTitle);
}

QVector<Track> MainWindow::tracksForArtistName(const QString &artistName) const
{
    const QString trimmed = artistName.trimmed();
    if (m_database == nullptr || trimmed.isEmpty()) {
        return {};
    }
    return m_librarySource == LibrarySource::Mpd
        ? m_database->mpdTracksForArtist(trimmed, mpdMusicDirectory())
        : m_database->tracksForArtist(trimmed);
}

void MainWindow::playNextAlbum(const QString &albumTitle)
{
    enqueueTracksFromMenu(tracksForAlbumTitle(albumTitle), QueueAddMode::PlayNext, false);
}

void MainWindow::addAlbumToQueue(const QString &albumTitle)
{
    enqueueTracksFromMenu(tracksForAlbumTitle(albumTitle), QueueAddMode::Append, false);
}

void MainWindow::playNextAlbumTemporary(const QString &albumTitle)
{
    enqueueTracksFromMenu(tracksForAlbumTitle(albumTitle), QueueAddMode::PlayNext, true);
}

void MainWindow::addAlbumToQueueTemporary(const QString &albumTitle)
{
    enqueueTracksFromMenu(tracksForAlbumTitle(albumTitle), QueueAddMode::Append, true);
}

void MainWindow::playQueueIndex(int index, bool notifyScrobbler, bool startPaused, bool explicitJump)
{
    m_player->playAt(index, notifyScrobbler, startPaused, explicitJump);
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
    if (m_playback->state() == PlaybackBackend::State::Playing || m_playback->state() == PlaybackBackend::State::Paused) {
        schedulePlaybackStateSave(false);
        m_lastHealthyTrackPath = m_player->currentTrack().path;
        m_lastHealthyPositionMs = positionMs;
    }
}

void MainWindow::updateCurrentAlbumArt()
{
    ++m_currentArtGeneration;
    // Show the fallback immediately; the cache replies asynchronously and the
    // generation guard drops stale results from fast track changes.
    m_rightSidebar->setAlbumArt(QString());
    m_playerBar->setAlbumArt(QString());

    const QString resolvedPath = resolvedReadPathForTrack(m_player->currentTrack());
    const QString directory = resolvedPath.isEmpty() ? m_player->currentTrack().parentDir : QFileInfo(resolvedPath).absolutePath();
    if (m_artworkCache != nullptr) {
        m_artworkCache->requestArtwork(QStringLiteral("current"), directory, resolvedPath, nowPlayingArtSize(),
                                       m_currentArtGeneration);
    }
}

QString MainWindow::databasePath() const
{
    return QDir(AppPaths::dataDir()).filePath(QStringLiteral("library.sqlite"));
}

QString MainWindow::playlistDatabasePath() const
{
    return QDir(AppPaths::dataDir()).filePath(QStringLiteral("playlists.sqlite"));
}

QVector<Track> MainWindow::tracksForPaths(const QStringList &paths) const
{
    QVector<Track> tracks;
    tracks.reserve(paths.size());
    for (const QString &path : paths) {
        if (path.isEmpty()) {
            continue;
        }
        const Track track = m_database->trackForPath(path);
        if (!track.path.isEmpty()) {
            tracks.push_back(track);
        }
    }
    return tracks;
}

static PlaylistItem playlistItemFromTrack(const Track &track, const QString &query)
{
    PlaylistItem item;
    item.trackPath = track.path;
    item.titleSnapshot = track.title.isEmpty() ? track.filename : track.title;
    item.artistSnapshot = track.artistName.isEmpty() ? track.albumArtistName : track.artistName;
    item.albumSnapshot = track.albumTitle;
    item.durationMs = track.durationMs;
    item.query = query;
    item.status = PlaylistItemStatus::Matched;
    item.effectiveRating0To100 = track.effectiveRating0To100;
    return item;
}

void MainWindow::openPlaylistAddModal(qint64 playlistId)
{
    if (m_playlistDb == nullptr || playlistId <= 0) {
        return;
    }
    const Playlist playlist = m_playlistDb->playlist(playlistId);
    auto *dialog = new PlaylistAddDialog(databasePath(), playlist.name, this);
    // Item ids added during this session, for C-/ undo (newest at the back).
    auto addedIds = std::make_shared<QVector<qint64>>();

    const auto refreshAdded = [this, dialog, playlistId]() {
        QSet<QString> paths;
        for (const PlaylistItem &item : m_playlistDb->items(playlistId)) {
            if (!item.trackPath.isEmpty()) {
                paths.insert(item.trackPath);
            }
        }
        dialog->setAddedPaths(paths);
    };
    refreshAdded();

    connect(dialog, &PlaylistAddDialog::itemChosen, this,
            [this, playlistId, addedIds, refreshAdded](const Track &track, const QString &query) {
                const qint64 id = m_playlistDb->addItem(playlistId, playlistItemFromTrack(track, query));
                if (id > 0) {
                    addedIds->push_back(id);
                    if (m_playlistView != nullptr) {
                        m_playlistView->reloadItems();
                        m_playlistView->reloadPlaylists();
                    }
                    syncPlaylistBackedQueue(playlistId);
                }
                refreshAdded();
            });
    connect(dialog, &PlaylistAddDialog::undoRequested, this,
            [this, playlistId, addedIds, refreshAdded, dialog]() {
                if (addedIds->isEmpty()) {
                    return;
                }
                const qint64 last = addedIds->takeLast();
                QString restoreQuery;
                for (const PlaylistItem &item : m_playlistDb->items(playlistId)) {
                    if (item.id == last) {
                        restoreQuery = item.query;
                        break;
                    }
                }
                m_playlistDb->removeItem(last);
                if (m_playlistView != nullptr) {
                    m_playlistView->reloadItems();
                    m_playlistView->reloadPlaylists();
                }
                syncPlaylistBackedQueue(playlistId);
                refreshAdded();
                dialog->setQueryText(restoreQuery);
            });

    dialog->exec();
    delete dialog;
    if (m_playlistView != nullptr) {
        m_playlistView->reloadItems();
        m_playlistView->reloadPlaylists();
    }
    syncPlaylistBackedQueue(playlistId);
}

void MainWindow::openPlaylistImportDialog(qint64 playlistId)
{
    if (m_playlistDb == nullptr || playlistId <= 0) {
        return;
    }
    const Playlist playlist = m_playlistDb->playlist(playlistId);
    PlaylistImportDialog dialog(databasePath(), playlist.name, this);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    commitImportResults(playlistId, dialog);
}

void MainWindow::commitImportResults(qint64 playlistId, const PlaylistImportDialog &dialog)
{
    commitImportItems(playlistId, dialog.results(), dialog.header(), dialog.resolvedPaths());
}

namespace {

// Fill a playlist item from a matcher outcome (the auto-resolved, no-triage path).
// Shared by the bulk commit and the live drop-import so a streamed item looks
// exactly like one the dialog would have produced.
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

PlaylistItem MainWindow::playlistItemFromImportMatch(const PlaylistImportMatch &match)
{
    PlaylistItem item;
    fillItemFromOutcome(item, match);
    applyImportProvenance(item, match);
    return item;
}

void MainWindow::commitImportItems(qint64 playlistId, const QVector<PlaylistImportMatch> &matches,
                                   const PlaylistImport::ImportHeader &header,
                                   const QHash<int, QString> &resolved)
{
    const Playlist playlist = m_playlistDb->playlist(playlistId);

    // Existing import source ids in this playlist → skip re-importing the same item.
    QSet<QString> seenExternalIds;
    const QVector<PlaylistItem> existingItems = m_playlistDb->items(playlistId);
    for (const PlaylistItem &existing : existingItems) {
        if (!existing.externalId.isEmpty()) {
            seenExternalIds.insert(existing.externalId);
        }
    }

    // Honor a JSONL playlist header: name an as-yet-empty target and fill a blank
    // comment. Renaming a populated playlist would surprise the user, so guard on it.
    if (header.present) {
        if (existingItems.isEmpty() && !header.name.isEmpty() && header.name != playlist.name) {
            m_playlistDb->renamePlaylist(playlistId, header.name);
        }
        if (!header.comment.isEmpty() && playlist.comment.isEmpty()) {
            m_playlistDb->setPlaylistComment(playlistId, header.comment);
        }
    }

    int added = 0;
    int skipped = 0;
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
            const Track picked = m_database->trackForPath(chosenPath);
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
        if (m_playlistDb->addItem(playlistId, item) > 0) {
            ++added;
            if (!externalId.isEmpty()) {
                seenExternalIds.insert(externalId);
            }
        }
    }
    if (m_playlistView != nullptr) {
        m_playlistView->reloadItems();
        m_playlistView->reloadPlaylists();
    }
    syncPlaylistBackedQueue(playlistId);
    const QString message = skipped > 0
        ? QStringLiteral("Imported %1 items into \"%2\" (%3 duplicates skipped)")
              .arg(added).arg(playlist.name).arg(skipped)
        : QStringLiteral("Imported %1 items into \"%2\"").arg(added).arg(playlist.name);
    statusBar()->showMessage(message, 5000);
}

void MainWindow::importAsNewPlaylist()
{
    if (m_playlistDb == nullptr) {
        return;
    }
    PlaylistImportDialog dialog(databasePath(), QStringLiteral("new playlist"), this);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    // Name the new playlist from the JSONL header, else ask.
    const PlaylistImport::ImportHeader header = dialog.header();
    QString name = header.present ? header.name.trimmed() : QString();
    if (name.isEmpty()) {
        bool ok = false;
        name = QInputDialog::getText(this, QStringLiteral("Import playlist"),
                                     QStringLiteral("Playlist name:"), QLineEdit::Normal,
                                     QStringLiteral("Imported playlist"), &ok)
                   .trimmed();
        if (!ok || name.isEmpty()) {
            return;
        }
    }
    const qint64 id = m_playlistDb->createPlaylist(name, header.comment);
    if (id <= 0) {
        return;
    }
    commitImportResults(id, dialog);
}

QString MainWindow::uniquePlaylistName(const QString &base) const
{
    QSet<QString> taken;
    for (const Playlist &p : m_playlistDb->playlists()) {
        taken.insert(p.name);
    }
    if (!taken.contains(base)) {
        return base;
    }
    for (int n = 2;; ++n) {  // distinct, never silently merge two same-named files
        const QString candidate = QStringLiteral("%1 (%2)").arg(base).arg(n);
        if (!taken.contains(candidate)) {
            return candidate;
        }
    }
}

void MainWindow::importDroppedFiles(const QStringList &paths)
{
    if (m_playlistDb == nullptr || m_database == nullptr || paths.isEmpty()) {
        return;
    }
    // Only accept drops while the playlist view is the active surface — a drop on
    // any other view is a no-op (the placeholder/spinner UX only makes sense here).
    if (m_mainView != MainView::Playlist) {
        return;
    }
    // Parse on the UI thread (cheap) and create one empty placeholder playlist per
    // file *now*, so they appear immediately; the slow matching runs in the worker
    // and fills each placeholder live.
    QVector<DropImportJob> jobs;
    for (const QString &file : paths) {
        PlaylistImport::ImportHeader header;
        QString error;
        const QVector<PlaylistImport::ImportEntry> entries =
            PlaylistImport::parseFile(file, &error, &header);
        if (entries.isEmpty()) {
            continue;
        }
        QString name = (header.present && !header.name.trimmed().isEmpty())
            ? header.name.trimmed()
            : QFileInfo(file).completeBaseName();
        if (name.isEmpty()) {
            name = QStringLiteral("Imported playlist");
        }
        const qint64 id = m_playlistDb->createPlaylist(uniquePlaylistName(name), header.comment);
        if (id <= 0) {
            continue;
        }
        jobs.push_back({id, entries});
        m_dropImportPlaylists.insert(id);
    }
    if (jobs.isEmpty()) {
        return;
    }

    // Surface the placeholders (with their spinners) and drop the user onto the
    // first one so they watch it fill.
    if (m_playlistView != nullptr) {
        m_playlistView->reloadPlaylists();
        for (const DropImportJob &job : jobs) {
            m_playlistView->setPlaylistImporting(job.playlistId, true);
        }
        m_playlistView->selectPlaylist(jobs.first().playlistId);
    }

    // An import is already running — auto-matching is linear, so queue these new
    // placeholders onto it instead of rejecting the drop. finishDropImport drains
    // the queue into the same worker (reusing its cached match index).
    if (m_dropImportWorker != nullptr) {
        m_pendingDropJobs.append(jobs);
        statusBar()->showMessage(
            QStringLiteral("Queued %1 more playlist(s) onto the running import…").arg(jobs.size()),
            0);
        return;
    }

    statusBar()->showMessage(
        QStringLiteral("Importing %1 playlist(s)… matching in the background (Esc to interrupt)")
            .arg(jobs.size()),
        0);

    qRegisterMetaType<PlaylistImportMatch>();
    qRegisterMetaType<DropImportJob>();
    qRegisterMetaType<QVector<DropImportJob>>();
    m_dropImportThread = new QThread(this);
    m_dropImportWorker = new PlaylistDropImportWorker(databasePath());
    m_dropImportWorker->moveToThread(m_dropImportThread);
    connect(m_dropImportThread, &QThread::finished, m_dropImportWorker, &QObject::deleteLater);
    connect(m_dropImportWorker, &PlaylistDropImportWorker::itemMatched,
            this, &MainWindow::onDropImportItemMatched, Qt::QueuedConnection);
    connect(m_dropImportWorker, &PlaylistDropImportWorker::playlistFinished,
            this, &MainWindow::onDropImportPlaylistFinished, Qt::QueuedConnection);
    connect(m_dropImportWorker, &PlaylistDropImportWorker::finished,
            this, &MainWindow::finishDropImport, Qt::QueuedConnection);
    connect(m_dropImportWorker, &PlaylistDropImportWorker::error, this, [this](const QString &message) {
        statusBar()->showMessage(QStringLiteral("Import error: %1").arg(message), 6000);
    });
    m_dropImportThread->start();
    QMetaObject::invokeMethod(m_dropImportWorker, "run", Qt::QueuedConnection,
                              Q_ARG(QVector<DropImportJob>, jobs));
}

void MainWindow::onDropImportItemMatched(qint64 playlistId, const PlaylistImportMatch &match)
{
    if (m_playlistDb == nullptr) {
        return;
    }
    // Drop late matches for a playlist whose import was stopped or deleted — the
    // worker may emit a few more before it notices the skip flag.
    if (!m_dropImportPlaylists.contains(playlistId)) {
        return;
    }
    const PlaylistItem item = playlistItemFromImportMatch(match);
    m_playlistDb->addItem(playlistId, item);
    if (m_playlistView != nullptr) {
        m_playlistView->refreshImportingPlaylist(playlistId);
    }
    syncPlaylistBackedQueue(playlistId);
}

void MainWindow::stopPlaylistImport(qint64 playlistId)
{
    // Queued but not yet started: just drop its job so the worker never sees it.
    m_pendingDropJobs.erase(
        std::remove_if(m_pendingDropJobs.begin(), m_pendingDropJobs.end(),
                       [playlistId](const DropImportJob &job) { return job.playlistId == playlistId; }),
        m_pendingDropJobs.end());
    // In flight: ask the worker to stop filling just this one.
    if (m_dropImportWorker != nullptr) {
        m_dropImportWorker->skipPlaylist(playlistId);
    }
    m_dropImportPlaylists.remove(playlistId);
    if (m_playlistView != nullptr) {
        m_playlistView->setPlaylistImporting(playlistId, false);
    }
}

void MainWindow::onDropImportPlaylistFinished(qint64 playlistId)
{
    m_dropImportPlaylists.remove(playlistId);
    if (m_playlistView != nullptr) {
        m_playlistView->setPlaylistImporting(playlistId, false);
        m_playlistView->refreshImportingPlaylist(playlistId);
    }
}

void MainWindow::cancelDropImport()
{
    if (m_dropImportWorker != nullptr) {
        m_dropImportWorker->requestStop();
        statusBar()->showMessage(QStringLiteral("Interrupting import…"), 2000);
    }
}

void MainWindow::finishDropImport(bool interrupted)
{
    // Drops that landed while this run was matching were queued; feed them to the
    // same worker (its match index is already built) instead of tearing down.
    if (!interrupted && !m_pendingDropJobs.isEmpty() && m_dropImportWorker != nullptr) {
        QVector<DropImportJob> next = std::move(m_pendingDropJobs);
        m_pendingDropJobs.clear();
        statusBar()->showMessage(
            QStringLiteral("Importing %1 more playlist(s)… (Esc to interrupt)").arg(next.size()), 0);
        QMetaObject::invokeMethod(m_dropImportWorker, "run", Qt::QueuedConnection,
                                  Q_ARG(QVector<DropImportJob>, next));
        return;  // worker/thread stay alive
    }
    m_pendingDropJobs.clear();
    // Clear any spinners still showing (an interrupt skips the rest).
    if (m_playlistView != nullptr) {
        for (const qint64 id : m_dropImportPlaylists) {
            m_playlistView->setPlaylistImporting(id, false);
        }
    }
    m_dropImportPlaylists.clear();
    if (m_dropImportThread != nullptr) {
        m_dropImportThread->quit();
        m_dropImportThread->wait(3000);
        m_dropImportThread = nullptr;
        m_dropImportWorker = nullptr;  // deleteLater on thread finish
    }
    if (m_playlistView != nullptr) {
        m_playlistView->reloadPlaylists();
        m_playlistView->reloadItems();
    }
    statusBar()->showMessage(
        interrupted ? QStringLiteral("Import interrupted, partial playlists kept.")
                    : QStringLiteral("Import complete. Resolve multi/pending via the 'e' edit modal."),
        6000);
}

void MainWindow::openPlaylistEditModal(qint64 playlistId, qint64 itemId, const QString &query)
{
    if (m_playlistDb == nullptr || playlistId <= 0 || itemId <= 0) {
        return;
    }
    const Playlist playlist = m_playlistDb->playlist(playlistId);
    auto *dialog = new PlaylistAddDialog(databasePath(), playlist.name, this);
    dialog->setEditMode(true);

    QSet<QString> paths;
    PlaylistItem editedItem;
    for (const PlaylistItem &item : m_playlistDb->items(playlistId)) {
        if (!item.trackPath.isEmpty()) {
            paths.insert(item.trackPath);
        }
        if (item.id == itemId) {
            editedItem = item;
        }
    }
    dialog->setAddedPaths(paths);
    dialog->setQueryText(query);
    // For MultiMatch imports, surface the stored candidate shortlist first.
    dialog->setPreferredPaths(editedItem.candidatePaths);

    // A one-line reference above the box: what this row expects. While an import
    // is unresolved it shows the immutable import string ("Imported as: …"); a
    // missing row shows the library track it had registered; otherwise it just
    // names the track being edited.
    const auto snapshotDisplay = [](const PlaylistItem &it) -> QString {
        QString name = it.artistSnapshot.isEmpty()
            ? it.titleSnapshot
            : QStringLiteral("%1 - %2").arg(it.artistSnapshot, it.titleSnapshot);
        if (!name.isEmpty() && !it.albumSnapshot.isEmpty()) {
            name += QStringLiteral(" · %1").arg(it.albumSnapshot);
        }
        return name;
    };
    const bool unresolvedImport = !editedItem.sourceText.isEmpty()
        && (editedItem.status == PlaylistItemStatus::Pending
            || editedItem.status == PlaylistItemStatus::MultiMatch
            || editedItem.status == PlaylistItemStatus::Approximate);
    QString context;
    if (unresolvedImport) {
        context = QStringLiteral("Imported as:  %1").arg(editedItem.sourceText);
    } else if (editedItem.status == PlaylistItemStatus::Missing) {
        const QString shown = snapshotDisplay(editedItem);
        const QString fallback = shown.isEmpty() ? editedItem.sourceText : shown;
        if (!fallback.isEmpty()) {
            context = QStringLiteral("Missing track was:  %1").arg(fallback);
        }
    } else if (const QString shown = snapshotDisplay(editedItem); !shown.isEmpty()) {
        context = QStringLiteral("Editing:  %1").arg(shown);
    }
    dialog->setEditContext(context);

    connect(dialog, &PlaylistAddDialog::itemChosen, this,
            [this, itemId, comment = editedItem.comment, sourceText = editedItem.sourceText](
                const Track &track, const QString &chosenQuery) {
                PlaylistItem item = playlistItemFromTrack(track, chosenQuery);
                item.id = itemId;
                item.comment = comment;        // a replacement pick must not drop the note
                item.sourceText = sourceText;  // nor the original imported string
                m_playlistDb->updateItem(item);
            });

    dialog->exec();
    delete dialog;
    if (m_playlistView != nullptr) {
        m_playlistView->reloadItems();
        m_playlistView->reloadPlaylists();
        // Keep keyboard focus on the row just edited rather than snapping to the top.
        m_playlistView->selectItemById(itemId);
    }
    syncPlaylistBackedQueue(playlistId);
}

void MainWindow::resolvePlaylistMultiMatches(qint64 playlistId)
{
    if (m_playlistDb == nullptr || m_database == nullptr || playlistId <= 0) {
        return;
    }
    int resolved = 0;
    int skipped = 0;
    for (const PlaylistItem &original : m_playlistDb->items(playlistId)) {
        if (original.status != PlaylistItemStatus::MultiMatch) {
            continue;
        }
        // The candidate list is the matcher's close set in ranked order, so the
        // first is the top guess (the one the edit modal hoists to the cursor).
        const QString topCandidate = original.candidatePaths.value(0);
        const Track track = topCandidate.isEmpty() ? Track() : m_database->trackForPath(topCandidate);
        if (track.path.isEmpty()) {   // no candidate, or it left the library
            ++skipped;
            continue;
        }
        PlaylistItem item = playlistItemFromTrack(track, original.query);
        item.id = original.id;
        // Auto-picked below the user's eye — flag Approximate so it stays marked
        // for a glance instead of passing as a confident match.
        item.status = PlaylistItemStatus::Approximate;
        item.comment = original.comment;             // keep the user's note,
        item.sourceText = original.sourceText;        // the immutable import string,
        item.externalId = original.externalId;        // the source id,
        item.addedAt = original.addedAt;              // and the original add time.
        item.candidatePaths = original.candidatePaths; // keep the shortlist for re-editing
        if (m_playlistDb->updateItem(item)) {
            ++resolved;
        }
    }
    if (m_playlistView != nullptr) {
        m_playlistView->reloadItems();
        m_playlistView->reloadPlaylists();
    }
    syncPlaylistBackedQueue(playlistId);
    if (resolved == 0 && skipped == 0) {
        return;
    }
    QString message = QStringLiteral("Resolved %1 multi-match%2 to best guess (Approximate; give them a glance).")
                          .arg(resolved)
                          .arg(resolved == 1 ? QString() : QStringLiteral("es"));
    if (skipped > 0) {
        message += QStringLiteral(" %1 skipped (no candidate in the library).").arg(skipped);
    }
    statusBar()->showMessage(message, 6000);
}

void MainWindow::openSemanticSearchDialog()
{
    if (m_semanticSearchDialog == nullptr) {
        m_semanticSearchDialog = new SemanticSearchDialog(m_core->databasePath(), m_core->featuresPath(), this);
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
                    addTracksToQueue(tracks);
                    playQueueIndex(static_cast<int>(m_player->queue().size()) - static_cast<int>(tracks.size()));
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
    if (m_playlistDb == nullptr || tracks.isEmpty()) {
        return;
    }
    const QVector<Playlist> playlists = m_playlistDb->playlists();
    QStringList names;
    names.reserve(playlists.size());
    for (const Playlist &p : playlists) {
        names << p.name;
    }
    bool ok = false;
    const QString chosen = QInputDialog::getItem(
        this, QStringLiteral("Add to playlist"), QStringLiteral("Playlist:"),
        names, 0, /*editable=*/true, &ok).trimmed();
    if (!ok || chosen.isEmpty()) {
        return;
    }
    qint64 id = 0;
    for (const Playlist &p : playlists) {
        if (p.name == chosen) {
            id = p.id;
            break;
        }
    }
    if (id <= 0) {
        id = m_playlistDb->createPlaylist(chosen);
    }
    if (id <= 0) {
        return;
    }
    for (const Track &track : tracks) {
        if (track.path.isEmpty()) {
            continue;
        }
        m_playlistDb->addItem(id, playlistItemFromTrack(track, QString()));
    }
    if (m_playlistView != nullptr) {
        m_playlistView->reloadItems();
        m_playlistView->reloadPlaylists();
    }
    syncPlaylistBackedQueue(id);
}

QString MainWindow::resolvedReadPathForTrack(const Track &track) const
{
    if (track.path.isEmpty()) {
        return {};
    }

    const PathResolver resolver(m_database->linkRoots());
    const PathResolution resolution = resolver.resolveLocalPath(track.path, PathUse::Read);
    return resolution.preferredPath;
}
