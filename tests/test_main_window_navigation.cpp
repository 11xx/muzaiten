#include "StoreFixtureFile.h"
#include <sstream>
#define private public
#include "app/AppCore.h"
#undef private
#include "app/AppPaths.h"
#include "core/Artist.h"
#include "core/MetadataBlob.h"
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "db/PlaylistDatabase.h"
#include "extensions/ExtensionHost.h"
#include "ipc/IpcServer.h"
#include "mpris/MprisService.h"
#include "player/PlayerCore.h"
#include "reco/RadioSession.h"
#include "scrobble/PlayEventRecorder.h"
#include "scrobble/ScrobbleDestination.h"
#include "ui/AlbumArtView.h"
#include "ui/AlbumGrid.h"
#include "ui/ArtistSidebar.h"
#include "ui/FileExplorerView.h"
#include "ui/MusicExplorerView.h"
#include "ui/NavigationBar.h"
#include "ui/PanelSearchController.h"
#include "ui/PlaylistView.h"
#include "ui/QueueSnapshotStore.h"
#include "ui/QueueStore.h"
#include "ui/QueueTable.h"
#include "ui/SelectionColors.h"
#include "ui/StopAfterDialog.h"
#include "ui/TrackTable.h"
#include "ui/SearchView.h"
#include "search/IndexCache.h"
#include "search/SearchWorker.h"

#define private public
#include "ui/MainWindow.h"
#include "ui/PlayerBar.h"
#include "ui/QueueScreen.h"
#include "ui/RightSidebar.h"
#include "ui/ExtensionsDialog.h"
#include "runtime/QueueSession.h"
#undef private
#include "NavigationFixture.h"

#include <QApplication>
#include <QEventLoop>
#include <functional>
#include <QDataStream>
#include <algorithm>
#include <QDateTime>
#include <QElapsedTimer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileDialog>
#include <QFontMetrics>
#include <QJsonArray>
#include <QJsonDocument>
#include <QAction>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QCheckBox>
#include <QInputDialog>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLayout>
#include <QProgressBar>
#include <QLocalSocket>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QScopeGuard>
#include <QSet>
#include <QStatusBar>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QSpinBox>
#include <QSystemTrayIcon>
#include <QTableView>
#include <QTableWidget>
#include <QVBoxLayout>
#include <QTemporaryDir>
#include <QTreeWidget>
#include <QTimer>
#include <QToolButton>
#include <QUuid>
#include <QtTest/QtTest>

#include <QPushButton>

#include <optional>

#include "AudioDeviceFixtures.h"
#include "FingerprintCursorFixture.h"
#include "SemanticDescendantFixture.h"
#include "playback/DirectDeviceResolver.h"
#include "playback/PlaybackProfileJson.h"

Q_DECLARE_METATYPE(Search::ScoredResult)
Q_DECLARE_METATYPE(QVector<Search::ScoredResult>)

namespace {

bool writeSilentWav(const QString &path, quint32 seconds = 1)
{
    constexpr quint32 sampleRate = 8000;
    constexpr quint16 channels = 1;
    constexpr quint16 bitsPerSample = 16;
    const quint32 sampleCount = sampleRate * seconds;
    const quint32 dataBytes = sampleCount * channels * (bitsPerSample / 8);

    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }
    QDataStream out(&file);
    out.setByteOrder(QDataStream::LittleEndian);
    out.writeRawData("RIFF", 4);
    out << quint32{36 + dataBytes};
    out.writeRawData("WAVEfmt ", 8);
    out << quint32{16} << quint16{1} << channels << sampleRate;
    out << quint32{sampleRate * channels * (bitsPerSample / 8)};
    out << quint16{channels * (bitsPerSample / 8)} << bitsPerSample;
    out.writeRawData("data", 4);
    out << dataBytes;
    for (quint32 sample = 0; sample < sampleCount; ++sample) {
        out << qint16{0};
    }
    return out.status() == QDataStream::Ok;
}

QStringList trackPaths(const QVector<Track> &tracks)
{
    QStringList paths;
    paths.reserve(tracks.size());
    for (const Track &track : tracks) {
        paths.push_back(track.path);
    }
    return paths;
}

QVector<Track> syntheticQueueTracks(int count)
{
    QVector<Track> tracks;
    tracks.reserve(count);
    for (int i = 0; i < count; ++i) {
        Track track;
        track.path = QStringLiteral("/temporary/queue-state/%1.flac").arg(i);
        track.title = QStringLiteral("Queue state %1").arg(i);
        tracks.push_back(track);
    }
    return tracks;
}

Track libraryTrack(const QString &path, const QString &artist, const QString &album,
                   const QString &title, int trackNumber = 1)
{
    Track track;
    track.path = path;
    track.parentDir = QFileInfo(path).absolutePath();
    track.filename = QFileInfo(path).fileName();
    track.title = title;
    track.artistName = artist;
    track.albumArtistName = artist;
    track.albumTitle = album;
    track.trackNumber = trackNumber;
    track.durationMs = 1000;
    track.fileSize = 1;
    track.fileMtime = 1;
    track.codec = QStringLiteral("wav");
    return track;
}

template <typename Store>
QJsonObject storedJsonObject(const Store &store, const QString &key)
{
    return QJsonDocument::fromJson(store.setting(key).toUtf8()).object();
}

void writeSnapshotRoot(MainWindow &window, const QJsonObject &root)
{
    window.m_state->setSetting(QStringLiteral("queue.snapshots"),
                               QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact)));
}

QJsonObject ipcRequest(AppCore &core, const QString &command, const QJsonObject &args = {})
{
    QLocalSocket socket;
    QEventLoop loop;
    QTimer deadline;
    deadline.setSingleShot(true);
    deadline.setInterval(1000);
    QObject::connect(&socket, &QLocalSocket::connected, &loop, [&]() {
        socket.write(QJsonDocument(QJsonObject{{QStringLiteral("command"), command},
                                                {QStringLiteral("args"), args}})
                         .toJson(QJsonDocument::Compact) + '\n');
    });
    QObject::connect(&socket, &QLocalSocket::readyRead, &loop, [&]() {
        if (socket.canReadLine()) loop.quit();
    });
    QObject::connect(&socket, &QLocalSocket::errorOccurred, &loop, &QEventLoop::quit);
    QObject::connect(&deadline, &QTimer::timeout, &loop, &QEventLoop::quit);
    socket.connectToServer(core.ipc()->serverPath());
    deadline.start();
    loop.exec();
    return QJsonDocument::fromJson(socket.readLine()).object();
}

bool demoNowPlaying(NavigationFixture &runtime, MainWindow &window, const QString &query,
                    bool playing, double positionRatio)
{
    struct Completion { bool done = false; bool ok = false; QString error; };
    auto result = std::make_shared<Completion>();
    if (!runtime.drain()) return false;
    window.showDemoNowPlaying(query, playing, positionRatio, [result](bool ok, QString error) {
        result->ok = ok; result->error = std::move(error); result->done = true;
    });
    if (!QTest::qWaitFor([result] { return result->done; }, 10000) || !runtime.drain()) return false;
    if (!result->ok) qWarning("Demo selection failed: %s", qPrintable(result->error));
    return result->ok;
}

QString navigationStateTemplate()
{
    const QString evidenceRoot = qEnvironmentVariable("MUZAITEN_TEST_EVIDENCE_DIR");
    return QDir(evidenceRoot.isEmpty() ? QDir::tempPath() : evidenceRoot)
        .filePath(QStringLiteral("navigation-XXXXXX"));
}

class WindowConstructionProbe final : public QObject {
public:
    std::function<void()> onConstruction;
    QSet<MainWindow *> windows;
    bool fired = false;
protected:
    bool eventFilter(QObject *object, QEvent *event) override
    {
        if (event->type() == QEvent::ChildAdded) {
            if (auto *window = qobject_cast<MainWindow *>(object)) {
                windows.insert(window);
                if (!fired) {
                    fired = true;
                    onConstruction();
                }
            }
        }
        return false;
    }
};

} // namespace

class MainWindowNavigationTest final : public QObject {
    Q_OBJECT

private slots:
    void supersededSearchDoesNotRestoreHiddenCount()
    {
        SearchView view;
        view.resize(900, 400);
        view.show();
        QCoreApplication::processEvents();
        QVERIFY(QMetaObject::invokeMethod(&view, "onIndexLoaded", Qt::DirectConnection,
                                          Q_ARG(int, 5)));
        QCoreApplication::processEvents();
        auto *query = view.findChild<QLineEdit *>();
        auto *hidden = view.findChild<QLabel *>(QStringLiteral("search.hiddenMatches"));
        QVERIFY(query != nullptr);
        QVERIFY(hidden != nullptr);
        query->setText(QStringLiteral("blue"));
        QVector<Search::ScoredResult> results;
        QVERIFY(QMetaObject::invokeMethod(&view, "onResultsReady", Qt::DirectConnection,
                                          Q_ARG(quint64, quint64{1}),
                                          Q_ARG(QVector<Search::ScoredResult>, results),
                                          Q_ARG(int, 0), Q_ARG(int, 2)));
        QTRY_VERIFY(!hidden->isHidden());
        QCoreApplication::processEvents();
        const int searchWidth = query->width();
        query->setText(QStringLiteral("green"));
        QVERIFY(hidden->isHidden());
        QCoreApplication::processEvents();
        QCOMPARE(query->width(), searchWidth);
        QVERIFY(QMetaObject::invokeMethod(&view, "onResultsReady", Qt::DirectConnection,
                                          Q_ARG(quint64, quint64{1}),
                                          Q_ARG(QVector<Search::ScoredResult>, results),
                                          Q_ARG(int, 0), Q_ARG(int, 2)));
        QVERIFY(hidden->isHidden());
    }

    void clearedSearchReleasesHiddenLabelWidth()
    {
        SearchView view;
        view.resize(900, 400);
        view.show();
        QCoreApplication::processEvents();
        QVERIFY(QMetaObject::invokeMethod(&view, "onIndexLoaded", Qt::DirectConnection,
                                          Q_ARG(int, 5)));
        QCoreApplication::processEvents();
        auto *query = view.findChild<QLineEdit *>();
        auto *hidden = view.findChild<QLabel *>(QStringLiteral("search.hiddenMatches"));
        QVERIFY(query != nullptr);
        QVERIFY(hidden != nullptr);
        const int emptyHiddenWidth = hidden->sizeHint().width();
        const int initialSearchWidth = query->width();
        QVERIFY(hidden->text().isEmpty());
        QVERIFY(!hidden->sizePolicy().retainSizeWhenHidden());

        // Showing hidden matches reserves label width and narrows the search box.
        query->setText(QStringLiteral("blue"));
        QVector<Search::ScoredResult> results;
        QVERIFY(QMetaObject::invokeMethod(&view, "onResultsReady", Qt::DirectConnection,
                                          Q_ARG(quint64, quint64{1}),
                                          Q_ARG(QVector<Search::ScoredResult>, results),
                                          Q_ARG(int, 0), Q_ARG(int, 2)));
        QTRY_VERIFY(!hidden->isHidden());
        QCoreApplication::processEvents();
        const int hiddenWidth = hidden->sizeHint().width();
        const int searchWidthWithHidden = query->width();
        QVERIFY(hiddenWidth > emptyHiddenWidth);
        QVERIFY(hidden->sizePolicy().retainSizeWhenHidden());

        // While a non-empty replacement query is pending, the label stays hidden
        // with retained width so the search box does not jitter.
        query->setText(QStringLiteral("green"));
        QVERIFY(hidden->isHidden());
        QCoreApplication::processEvents();
        QCOMPARE(hidden->sizeHint().width(), hiddenWidth);
        QCOMPARE(query->width(), searchWidthWithHidden);

        // Settling on zero hidden matches clears the label text and releases its width.
        QVERIFY(QMetaObject::invokeMethod(&view, "onResultsReady", Qt::DirectConnection,
                                          Q_ARG(quint64, quint64{2}),
                                          Q_ARG(QVector<Search::ScoredResult>, results),
                                          Q_ARG(int, 0), Q_ARG(int, 0)));
        QTRY_VERIFY(hidden->text().isEmpty());
        QVERIFY(hidden->isHidden());
        QVERIFY(!hidden->sizePolicy().retainSizeWhenHidden());
        QCoreApplication::processEvents();
        QCOMPARE(hidden->sizeHint().width(), emptyHiddenWidth);
        const int searchWidthWithoutHidden = query->width();
        QVERIFY(searchWidthWithoutHidden > searchWidthWithHidden);

        // Clearing the query also clears hidden-match text and releases reserved width.
        query->setText(QStringLiteral("blue"));
        QVERIFY(QMetaObject::invokeMethod(&view, "onResultsReady", Qt::DirectConnection,
                                          Q_ARG(quint64, quint64{3}),
                                          Q_ARG(QVector<Search::ScoredResult>, results),
                                          Q_ARG(int, 0), Q_ARG(int, 2)));
        QTRY_VERIFY(!hidden->isHidden());
        QCoreApplication::processEvents();
        QVERIFY(hidden->sizeHint().width() > emptyHiddenWidth);
        QCOMPARE(query->width(), searchWidthWithHidden);

        query->clear();
        QVERIFY(hidden->isHidden());
        QVERIFY(hidden->text().isEmpty());
        QVERIFY(!hidden->sizePolicy().retainSizeWhenHidden());
        QCoreApplication::processEvents();
        QCOMPARE(hidden->sizeHint().width(), emptyHiddenWidth);
        QCOMPARE(query->width(), searchWidthWithoutHidden);
        QVERIFY(query->width() > searchWidthWithHidden);
        QVERIFY(QMetaObject::invokeMethod(&view, "onIndexLoaded", Qt::DirectConnection,
                                          Q_ARG(int, 5)));
        QCoreApplication::processEvents();
        QCOMPARE(query->width(), initialSearchWidth);
    }

    void hiddenCountColorTracksPalette()
    {
        SearchView view;
        auto *hidden = view.findChild<QLabel *>(QStringLiteral("search.hiddenMatches"));
        QVERIFY(hidden != nullptr);
        const auto check = [&view, hidden](const QColor &foreground, const QColor &background) {
            QPalette palette = view.palette();
            palette.setColor(QPalette::WindowText, foreground);
            palette.setColor(QPalette::Window, background);
            view.setPalette(palette);
            QCoreApplication::processEvents();
            QCOMPARE(hidden->palette().color(QPalette::WindowText),
                     QColor((2 * foreground.red() + background.red()) / 3,
                            (2 * foreground.green() + background.green()) / 3,
                            (2 * foreground.blue() + background.blue()) / 3));
        };
        check(QColor(15, 35, 55), QColor(225, 235, 245));
        check(QColor(235, 225, 215), QColor(25, 35, 45));
    }

    void startupEnqueueDuringWindowConstruction_data()
    {
        QTest::addColumn<bool>("savedQueue");
        QTest::newRow("empty") << false;
        QTest::newRow("saved") << true;
    }

    void startupEnqueueDuringWindowConstruction()
    {
        QFETCH(bool, savedQueue);
        QTemporaryDir audioRoot;
        QVERIFY(audioRoot.isValid());
        QJsonArray paths;
        for (const char *name : {"a.wav", "b.wav", "c.wav"}) {
            const QString path = audioRoot.filePath(QString::fromLatin1(name));
            QVERIFY(writeSilentWav(path, 20));
            paths.append(path);
        }
        const QVector<Track> saved = savedQueue ? syntheticQueueTracks(2) : QVector<Track>{};
        {
            NavigationFixture fixtureRuntime;
            QVERIFY2(fixtureRuntime.start(), qPrintable(fixtureRuntime.startupError()));
            AppCore &fixture = fixtureRuntime.core();
            fixture.player()->resetQueue(saved);
            fixture.queueSession()->saveQueueState();
        }
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        QSignalSpy resets(core.player(), &PlayerCore::queueReset);
        QJsonObject enqueueReply;
        QJsonObject raiseReply;
        WindowConstructionProbe probe;
        probe.onConstruction = [&]() {
            QVERIFY(coreRuntime.window() == nullptr);
            enqueueReply = ipcRequest(core, QStringLiteral("enqueue"),
                {{QStringLiteral("paths"), paths}, {QStringLiteral("play"), true}});
            emit core.mpris()->raiseRequested();
            raiseReply = ipcRequest(core, QStringLiteral("raise"));
            // Deliver the queued IPC Raise while the outer constructor owns creation.
            QCoreApplication::sendPostedEvents(&core, QEvent::MetaCall);
        };
        qApp->installEventFilter(&probe);
        const auto removeProbe = qScopeGuard([&]() { qApp->removeEventFilter(&probe); });
        coreRuntime.showWindow();
        QVERIFY(probe.fired);
        QVERIFY(enqueueReply.value(QStringLiteral("ok")).toBool());
        QCOMPARE(enqueueReply.value(QStringLiteral("enqueued")).toInt(), 3);
        QVERIFY(raiseReply.value(QStringLiteral("ok")).toBool());
        QStringList expected = trackPaths(saved);
        for (const QJsonValue &path : paths) expected.append(path.toString());
        QCOMPARE(trackPaths(core.player()->queue()), expected);
        QCOMPARE(core.player()->currentTrack().path, paths.first().toString());
        QCOMPARE(core.player()->queueIndex(), saved.size());
        QCOMPARE(resets.count(), 0);
        QCOMPARE(probe.windows.size(), 1);
        QCOMPARE(coreRuntime.window()->m_queueStore->tracks().size(), expected.size());
        core.player()->stop();
    }

    void ratingPlayingTrackRefreshesSnapshotAndPlayer()
    {
        QTemporaryDir audioRoot;
        QVERIFY(audioRoot.isValid());
        const QString path = audioRoot.filePath(QStringLiteral("rated.wav"));
        QVERIFY(writeSilentWav(path, 20));
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        AppCore &core = coreRuntime.core();
        Track track;
        track.path = path;
        track.parentDir = audioRoot.path();
        track.filename = QStringLiteral("rated.wav");
        track.title = QStringLiteral("Rated");
        track.fileSize = 1;
        track.fileMtime = 1;
        QVERIFY2(core.database()->upsertTrack(track), qPrintable(core.database()->lastError()));
        core.ratingSyncService()->setLocalSource(false);
        core.player()->resetQueue({track}, 0);
        core.player()->playAt(0, false);
        QVERIFY(coreRuntime.drain());
        QCOMPARE(core.player()->currentTrack().path, path);
        QSignalSpy updated(coreRuntime.client()->player(), &PlayerClient::currentTrackUpdated);

        core.ratingSyncService()->applyTrackRating(core.player()->currentTrack(), 80, QStringLiteral("test"));
        QVERIFY(coreRuntime.drain());

        QCOMPARE(coreRuntime.client()->snapshot().currentTrack.effectiveRating0To100, 80);
        QVERIFY(updated.count() >= 1);
        QCOMPARE(updated.last().at(0).value<Track>().effectiveRating0To100, 80);
        core.player()->stop();
    }

    void restoredQueueIsReadyForIpcAndMprisWithoutAWindow()
    {
        QTemporaryDir audioRoot;
        QVERIFY(audioRoot.isValid());
        QVector<Track> tracks = syntheticQueueTracks(2);
        for (int i = 0; i < tracks.size(); ++i) {
            tracks[i].path = audioRoot.filePath(QStringLiteral("%1.wav").arg(i));
            tracks[i].codec = QStringLiteral("wav");
            QVERIFY(writeSilentWav(tracks[i].path, 20));
        }
        {
            NavigationFixture fixtureRuntime;
            QVERIFY2(fixtureRuntime.start(), qPrintable(fixtureRuntime.startupError()));
            AppCore &fixture = fixtureRuntime.core();
            fixture.player()->resetQueue(tracks, 0, 2);
            fixture.player()->setRepeatMode(RepeatMode::All);
            fixture.player()->playAt(0, false, true);
            QTRY_COMPARE(fixture.backend()->state(), PlaybackBackend::State::Paused);
            fixture.queueSession()->saveQueueState();
            QVERIFY(fixture.settings()->setSetting(QStringLiteral("playback.state"),
                QString::fromUtf8(QJsonDocument(QJsonObject{{QStringLiteral("queueIndex"), 0},
                    {QStringLiteral("trackPath"), tracks.first().path},
                    {QStringLiteral("positionMs"), QStringLiteral("0")},
                    {QStringLiteral("state"), QStringLiteral("paused")}}).toJson(QJsonDocument::Compact))));
        }
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        QVERIFY(coreRuntime.window() == nullptr);
        QVERIFY(core.backend()->hasSource());
        QCOMPARE(trackPaths(core.player()->queue()), trackPaths(tracks));
        QCOMPARE(core.player()->currentTrack().path, tracks.first().path);
        QVERIFY(core.mpris()->canPlay());
        QVERIFY(core.mpris()->canGoNext());
        QCOMPARE(core.mpris()->loopStatus(), QStringLiteral("Playlist"));
        const QJsonObject reply = ipcRequest(core, QStringLiteral("queue"));
        QVERIFY(reply.value(QStringLiteral("ok")).toBool());
        QCOMPARE(reply.value(QStringLiteral("tracks")).toArray().size(), 2);
        QCOMPARE(reply.value(QStringLiteral("index")).toInt(-1), 0);
        emit core.mpris()->playRequested();
        QCOMPARE(core.player()->currentTrack().path, tracks.first().path);
        emit core.mpris()->nextRequested();
        QCOMPARE(core.player()->currentTrack().path, tracks.last().path);
        QVERIFY(coreRuntime.window() == nullptr);
        core.player()->stop();
    }

    void headlessQueueChangesPersistAndSurviveReopen()
    {
        QTemporaryDir audioRoot;
        QVERIFY(audioRoot.isValid());
        QVector<Track> tracks = syntheticQueueTracks(3);
        for (int i = 0; i < tracks.size(); ++i) {
            tracks[i].path = audioRoot.filePath(QStringLiteral("%1.wav").arg(i));
            tracks[i].codec = QStringLiteral("wav");
            QVERIFY(writeSilentWav(tracks[i].path, 20));
        }
        QString identity;
        {
            NavigationFixture coreRuntime;
            QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
            [[maybe_unused]] AppCore &core = coreRuntime.core();
            core.player()->resetQueue(tracks.mid(0, 2), 0);
            core.queueSession()->setPlaylistSyncMode(PlaylistSyncMode::LiveMirror);
            core.queueSession()->setQueueIdentity(QStringLiteral("queue:playlist"), QStringLiteral("playlist"),
                                                  core.playlistDatabase()->createPlaylist(QStringLiteral("Source")),
                                                  QStringLiteral("Source"));
            identity = core.queueSession()->queueId();
            coreRuntime.showWindow();
            QVERIFY(coreRuntime.window()->queueIsPlaylistSourced());
            coreRuntime.releaseWindow();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            QVERIFY(coreRuntime.window() == nullptr);
            QCOMPARE(ipcRequest(core, QStringLiteral("enqueue"),
                {{QStringLiteral("paths"), QJsonArray{tracks.last().path}}, {QStringLiteral("next"), true}})
                         .value(QStringLiteral("enqueued")).toInt(), 1);
            QCOMPARE(core.playlistDatabase()->items(core.queueSession()->sourcePlaylistId()).size(), 1);
            core.player()->next();
            core.player()->setShuffleMode(ShuffleMode::Queue);
            core.player()->updateTrackRating(tracks.last().path, 80, true);
            auto *saveTimer = core.queueSession()->findChild<QTimer *>();
            QVERIFY(saveTimer != nullptr && saveTimer->isActive());
            // Trigger the owned debounce deterministically after window deletion.
            QVERIFY(QMetaObject::invokeMethod(saveTimer, "timeout", Qt::DirectConnection));
            QVERIFY(!saveTimer->isActive());
            const QJsonObject structure = storedJsonObject(*core.settings(), QStringLiteral("queue.state"));
            QCOMPARE(structure.value(QStringLiteral("queueId")).toString(), identity);
            QCOMPARE(structure.value(QStringLiteral("queueSourceKind")).toString(), QStringLiteral("playlist"));
            QCOMPARE(structure.value(QStringLiteral("tracks")).toArray().size(), 3);
            QCOMPARE(structure.value(QStringLiteral("tracks")).toArray().at(1).toObject()
                         .value(QStringLiteral("effectiveRating0To100")).toInt(), 80);
            const QStringList expected = trackPaths(core.player()->queue());
            const int index = core.player()->queueIndex();
            const int boundary = core.player()->playNextInsertIndex();
            QSignalSpy resets(core.player(), &PlayerCore::queueReset);
            coreRuntime.showWindow();
            QCOMPARE(trackPaths(core.player()->queue()), expected);
            QCOMPARE(core.player()->queueIndex(), index);
            QCOMPARE(core.player()->playNextInsertIndex(), boundary);
            QCOMPARE(core.player()->shuffleMode(), ShuffleMode::Queue);
            QCOMPARE(core.queueSession()->queueId(), identity);
            QVERIFY(coreRuntime.window()->queueIsPlaylistSourced());
            QCOMPARE(coreRuntime.window()->m_playerBar->m_shuffleMode, ShuffleMode::Queue);
            QCOMPARE(coreRuntime.window()->m_queueStore->currentIndex(), index);
            QCOMPARE(resets.count(), 0);
            coreRuntime.releaseWindow();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            core.player()->appendTracks({tracks.first()});
            // Destruction must flush a pending headless save as well.
            core.player()->stop();
        }
        NavigationFixture restoredRuntime;
        QVERIFY2(restoredRuntime.start(), qPrintable(restoredRuntime.startupError()));
        AppCore &restored = restoredRuntime.core();
        QVERIFY(restoredRuntime.window() == nullptr);
        QCOMPARE(restored.player()->queue().size(), 4);
        QCOMPARE(restored.queueSession()->queueId(), identity);
        QCOMPARE(restored.player()->shuffleMode(), ShuffleMode::Queue);
        QCOMPARE(restored.player()->queueIndex(), 1);
        QCOMPARE(restored.player()->playNextInsertIndex(), 2);
    }

    void normalSearchReopenRefreshesRetaggedRows()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        Track track;
        track.path = QStringLiteral("/cache/example.flac");
        track.parentDir = QStringLiteral("/cache");
        track.filename = QStringLiteral("example.flac");
        track.title = QStringLiteral("Original");
        track.artistName = track.albumArtistName = QStringLiteral("Artist");
        track.albumTitle = QStringLiteral("Album");
        QVERIFY(core.database()->upsertTrack(track));
        const QString cache = Search::IndexCache::defaultPath();
        {
            auto windowOwner = coreRuntime.makeWindow();
            MainWindow &window = *windowOwner;
            window.switchMainView(MainView::Search);
            QTRY_COMPARE(Search::IndexCache::read(cache).records.value(0).title, QStringLiteral("Original"));
        }
        track.title = QStringLiteral("Retagged");
        QVERIFY(core.database()->upsertTrack(track));
        {
            Search::SearchWorker worker(core.stores().library(false));
            worker.rebuildIndex();
            worker.clearIndex();
            QCoreApplication::processEvents();
            QCOMPARE(Search::IndexCache::read(cache).records.value(0).title, QStringLiteral("Original"));
        }
        auto reopenedOwner = coreRuntime.makeWindow();
        MainWindow &reopened = *reopenedOwner;
        reopened.switchMainView(MainView::Search);
        QTRY_COMPARE(Search::IndexCache::read(cache).records.value(0).title, QStringLiteral("Retagged"));
    }

    void searchSubmissionCoalescesObsoleteQueries()
    {
        Search::SearchWorker worker(StoreFixtureFile::at(QStringLiteral("unused")));
        QSignalSpy results(&worker, &Search::SearchWorker::resultsReady);
        worker.submitQuery(1, QStringLiteral("first"), false);
        worker.submitQuery(2, QString(), false);
        QTRY_COMPARE(results.count(), 1);
        QCOMPARE(results.first().first().toULongLong(), quint64(2));
    }

    void forcedSearchRefreshReadsChangedRowsWithSameSignature()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        Track track;
        track.path = QStringLiteral("/review/example.flac");
        track.parentDir = QStringLiteral("/review");
        track.filename = QStringLiteral("example.flac");
        track.title = QStringLiteral("Original");
        track.artistName = track.albumArtistName = QStringLiteral("Artist");
        track.albumTitle = QStringLiteral("Album");
        QVERIFY(core.database()->upsertTrack(track));
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        window.switchMainView(MainView::Search);
        const QString cache = Search::IndexCache::defaultPath();
        QTRY_COMPARE(Search::IndexCache::read(cache).records.value(0).title, QStringLiteral("Original"));
        track.title = QStringLiteral("Changed");
        QVERIFY(core.database()->upsertTrack(track));
        window.m_searchView->forceRefresh();
        QTRY_COMPARE(Search::IndexCache::read(cache).records.value(0).title, QStringLiteral("Changed"));
    }

    void desktopShellOwnsItsWindowUntilDestruction()
    {
        QPointer<MainWindow> window;
        {
            NavigationFixture coreRuntime;
            QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
            [[maybe_unused]] AppCore &core = coreRuntime.core();
            coreRuntime.showWindow();
            window = coreRuntime.window();
            QVERIFY(!window.isNull());
        }
        QVERIFY2(window.isNull(), "The window must not outlive DesktopShell");
    }

    void init()
    {
        QVERIFY(m_stateRoot.isValid());
        if (!qEnvironmentVariableIsEmpty("MUZAITEN_TEST_EVIDENCE_DIR")) {
            m_stateRoot.setAutoRemove(false);
            qInfo("Retained fixture: %s", qPrintable(m_stateRoot.path()));
        }
        QString testName = QString::fromLatin1(QTest::currentTestFunction());
        if (qstrlen(QTest::currentDataTag()) > 0) testName += QLatin1Char('/') + QString::fromLatin1(QTest::currentDataTag());
        const QString testStateRoot = m_stateRoot.filePath(testName);
        QVERIFY(QDir().mkpath(testStateRoot));
        qputenv("MUZAITEN_STATE_ROOT", testStateRoot.toUtf8());
        qputenv("MUZAITEN_DEMO_SILENT_AUDIO", "1");
    }

    void cleanup()
    {
        qunsetenv("MUZAITEN_STATE_ROOT");
        qunsetenv("MUZAITEN_DEMO_SILENT_AUDIO");
    }

    void constructsAndNavigatesEveryMainView()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;

        QVERIFY(window.m_queueScreen == nullptr);
        QVERIFY(window.m_searchView == nullptr);
        QVERIFY(window.m_libraryFileExplorer == nullptr);
        QVERIFY(window.m_freeRoamFileExplorer == nullptr);
        QVERIFY(window.m_musicExplorerView == nullptr);
        QVERIFY(window.m_playlistView == nullptr);

        window.persistViewState();
        window.switchMainView(MainView::LibraryPanels);
        window.switchMainView(MainView::LibraryMusicExplorer);
        window.switchMainView(MainView::LibraryFileExplorer);
        window.switchMainView(MainView::FreeRoamFileExplorer);
        window.switchMainView(MainView::Search);
        window.switchMainView(MainView::Queue);
        window.switchMainView(MainView::Playlist);
        window.saveAllViewSettings();
        window.resetViewPreferences();
        window.persistViewState();

        QVERIFY(window.m_rootSplitter != nullptr);
        QVERIFY(window.m_libraryFileExplorer != nullptr);
        QVERIFY(window.m_freeRoamFileExplorer != nullptr);
        QVERIFY(window.m_musicExplorerView != nullptr);
        QVERIFY(window.m_searchView != nullptr);
        QVERIFY(window.m_queueScreen != nullptr);
        QVERIFY(window.m_playlistView != nullptr);
    }

    void demoNowPlayingJoinsQueueAndFallsBackWithoutPlayback()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        Track first;
        first.path = QStringLiteral("/demo/first.flac");
        first.parentDir = QStringLiteral("/demo");
        first.filename = QStringLiteral("first.flac");
        first.title = QStringLiteral("First");
        first.artistName = first.albumArtistName = QStringLiteral("Artist");
        first.albumTitle = QStringLiteral("Album");
        Track second = first;
        second.path = QStringLiteral("/demo/second.flac");
        second.filename = QStringLiteral("second.flac");
        second.title = QStringLiteral("Second");
        QVERIFY2(core.database()->upsertTrack(first), qPrintable(core.database()->lastError()));
        QVERIFY2(core.database()->upsertTrack(second), qPrintable(core.database()->lastError()));
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        core.player()->resetQueue({first}, 0, 1);
        QVERIFY(demoNowPlaying(coreRuntime, window, second.path, true, 0.5));
        QCOMPARE(core.player()->queue().size(), 2);
        QCOMPARE(core.player()->queueIndex(), 1);
        QCOMPARE(window.m_queueStore->tracks().size(), 2);
        QCOMPARE(window.m_queueStore->currentIndex(), 1);
        QCOMPARE(core.player()->currentTrack().path, second.path);
        window.showDemoQueue(QStringLiteral("artist first"));
        auto *queueTable = window.m_queueScreen->findChild<QueueTable *>();
        QVERIFY(queueTable != nullptr);
        QCOMPARE(queueTable->currentRow(), 0);
        QCOMPARE(core.player()->currentTrack().path, second.path);
        window.showDemoQueue(QStringLiteral("no such selection"));
        QCOMPARE(queueTable->currentRow(), 1);
        queueTable->applyViewSettingsJson(QStringLiteral("{\"currentRow\":0}"));
        window.showDemoQueue(QStringLiteral("artist second"));
        window.resize(900, 600);
        window.show();
        QCoreApplication::processEvents();
        QCOMPARE(queueTable->currentRow(), 1);
        QVERIFY(demoNowPlaying(coreRuntime, window, second.path, false, 0.5));
        QCOMPARE(core.player()->queue().size(), 2);
        QVERIFY(demoNowPlaying(coreRuntime, window, QStringLiteral("no such song"), false, 0.5));
        QCOMPARE(core.player()->currentTrack().path, first.path);
        core.player()->resetQueue({});
        QVERIFY(demoNowPlaying(coreRuntime, window, QStringLiteral("no such song"), false, 0.5));
        QVERIFY(!core.player()->currentTrack().path.isEmpty());
        QCOMPARE(core.player()->queue().size(), 1);
        QVERIFY(window.showDemoAlbum(QStringLiteral("absent artist"), QStringLiteral("absent album")));
        QTRY_COMPARE(window.m_artistSidebar->currentArtistName(), QStringLiteral("Artist"));
        QTRY_COMPARE(window.m_albumGrid->currentAlbumTitle(), QStringLiteral("Album"));
        window.showDemoLibraryTrack(QStringLiteral("artist second"));
        QTRY_COMPARE(window.m_trackTable->rowCount(), 2);
        QCOMPARE(window.m_trackTable->searchDocuments().at(window.m_trackTable->currentRow()).fields.first().text,
                 QStringLiteral("Second"));
        window.showDemoFileExplorer(true, QStringLiteral("/demo/"), QStringLiteral("second artist"));
        QTRY_COMPARE(window.m_libraryFileExplorer->currentDirectory(), QStringLiteral("/demo"));
        auto *tree = window.m_libraryFileExplorer->findChild<QTreeWidget *>();
        QVERIFY(tree != nullptr && tree->currentItem() != nullptr);
        QVERIFY(tree->currentItem()->text(0).contains(QStringLiteral("Second"), Qt::CaseInsensitive));
    }

    void demoSelectsPlaylistAndBothFileExplorers()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        const qint64 one = core.playlistDatabase()->createPlaylist(QStringLiteral("One"));
        const qint64 two = core.playlistDatabase()->createPlaylist(QStringLiteral("Two"));
        QVERIFY(one > 0 && two > 0);
        PlaylistItem item;
        item.titleSnapshot = QStringLiteral("First song");
        item.trackPath = QStringLiteral("/demo/first.flac");
        QVERIFY(core.playlistDatabase()->addItem(two, item) > 0);
        item.titleSnapshot = QStringLiteral("Selected song");
        item.trackPath = QStringLiteral("/demo/selected.flac");
        QVERIFY(core.playlistDatabase()->addItem(two, item) > 0);
        window.showDemoPlaylist(QStringLiteral("two"), QStringLiteral("Selected"));
        QCOMPARE(window.m_mainView, MainView::Playlist);
        QTRY_COMPARE(window.m_playlistView->currentPlaylistId(), two);
        auto *table = window.m_playlistView->findChild<QTableView *>(QStringLiteral("PlaylistItemTable"));
        QVERIFY(table != nullptr);
        QTRY_COMPARE(table->currentIndex().row(), 1);
        window.showDemoPlaylist(QStringLiteral("absent"), QStringLiteral("absent"));
        QTRY_COMPARE(window.m_playlistView->currentPlaylistId(), core.playlistDatabase()->playlists().first().id);
        window.showDemoFileExplorer(true, QStringLiteral("/does-not-exist"), QStringLiteral("absent"));
        QCOMPARE(window.m_mainView, MainView::LibraryFileExplorer);
        QTRY_COMPARE(window.m_libraryFileExplorer->currentDirectory(), QString());
        window.showDemoFileExplorer(false, m_stateRoot.path(), QStringLiteral("absent"));
        QCOMPARE(window.m_mainView, MainView::FreeRoamFileExplorer);
        QTRY_COMPARE(window.m_freeRoamFileExplorer->currentDirectory(), m_stateRoot.path());
        QVERIFY(window.showDemoAlbum(QStringLiteral("absent"), QStringLiteral("absent")));
        QCOMPARE(window.m_mainView, MainView::LibraryPanels);
    }

    void demoProfileSuppressesPlaybackRestoreAndScrobbling()
    {
        qApp->setProperty("muzaiten.demoScreensDir", QStringLiteral("isolated-demo"));
        const auto restore = qScopeGuard([] { qApp->setProperty("muzaiten.demoScreensDir", QVariant()); });
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        const auto closeWindow = qScopeGuard([&coreRuntime] { coreRuntime.releaseWindow(); });
        coreRuntime.showWindow();
        QVERIFY(core.scrobbleOffline());
        QVERIFY(coreRuntime.window()->scrobbleOffline());
        QVERIFY(!core.m_resumeDone);
    }

    void explorerSearchUsesDisplayedMetadataAndQuietMissingValues()
    {
        Track first;
        first.path = QStringLiteral("/library/first.flac");
        first.filename = QStringLiteral("first.flac");
        first.title = QStringLiteral("First");
        first.artistName = QStringLiteral("Other artist");
        first.albumTitle = QStringLiteral("Album");
        Track target = first;
        target.path = QStringLiteral("/private-token/rare-filename.flac");
        target.filename = QStringLiteral("rare-filename.flac");
        target.title = QStringLiteral("Stargazer (rough mix)");
        target.artistName = QStringLiteral("Rainbow");
        target.albumTitle = QStringLiteral("Rising");
        FileExplorerView view;
        view.setMode(FileExplorerMode::Library);
        view.setLibraryEntries({}, {first, target});
        auto *tree = view.findChild<QTreeWidget *>();
        QVERIFY(tree != nullptr);
        view.selectTrackForDemo(QStringLiteral("rainbow stargazer rough"));
        QCOMPARE(tree->currentItem()->text(0), target.title);
        view.selectTrackForDemo(QStringLiteral("rare-filename.flac"));
        QCOMPARE(tree->currentItem()->text(0), first.title);
        view.selectTrackForDemo(QStringLiteral("private-token"));
        QCOMPARE(tree->currentItem()->text(0), first.title);
        Track empty;
        empty.path = QStringLiteral("/library/05. Untagged.flac");
        empty.filename = QStringLiteral("05. Untagged.flac");
        empty.title = QStringLiteral("05. Untagged");
        empty.artistName = QStringLiteral("[unknown artist]");
        empty.albumTitle = QStringLiteral("[unknown album]");
        view.setLibraryEntries({}, {empty});
        view.selectTrackForDemo(QStringLiteral("untagged"));
        QCOMPARE(tree->currentItem()->text(0), empty.filename);
        QCOMPARE(tree->currentItem()->text(1), QStringLiteral("—"));
        QCOMPARE(tree->currentItem()->text(2), QStringLiteral("—"));
        QPalette palette = view.palette();
        palette.setColor(QPalette::Disabled, QPalette::Text, QColor(120, 130, 140));
        view.setPalette(palette);
        QCOMPARE(tree->currentItem()->foreground(1).color(), QColor(120, 130, 140));
    }

    void appCoreSweepsOrphanScrobbleTokenRows()
    {
        const QString validId = QStringLiteral("77777777-7777-4777-8777-777777777777");
        const QString discardedId = QStringLiteral("88888888-8888-4888-8888-888888888888");
        const QString validKey = ScrobbleDestinationConfig::tokenSettingKey(validId);
        const QString discardedKey = ScrobbleDestinationConfig::tokenSettingKey(discardedId);
        const QString unrelatedKey = ScrobbleDestinationConfig::customTokenSettingPrefix()
            + discardedId + QStringLiteral(".note");
        const QString tokenShapedUnrelatedKey = ScrobbleDestinationConfig::customTokenSettingPrefix()
            + validId + QStringLiteral(".backup.token");
        const QJsonObject document{
            {QStringLiteral("version"), 1},
            {QStringLiteral("destinations"), QJsonArray{
                QJsonObject{
                    {QStringLiteral("id"), validId},
                    {QStringLiteral("type"), QStringLiteral("listenbrainz")},
                    {QStringLiteral("name"), QStringLiteral("Valid")},
                    {QStringLiteral("apiRoot"), QStringLiteral("https://valid.example/1")},
                },
                QJsonObject{
                    {QStringLiteral("id"), discardedId},
                    {QStringLiteral("type"), QStringLiteral("listenbrainz")},
                    {QStringLiteral("name"), QStringLiteral("Discarded")},
                    {QStringLiteral("apiRoot"), QStringLiteral("ftp://discarded.example/1")},
                },
            }},
        };
        const QString databasePath = QDir(m_stateRoot.filePath(QString::fromLatin1(QTest::currentTestFunction())))
                                         .filePath(QStringLiteral("data/library.sqlite"));
        {
            Database seed(QStringLiteral("appcore-scrobble-seed-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
            QVERIFY2(seed.open(databasePath), qPrintable(seed.lastError()));
            QVERIFY2(seed.setSetting(ScrobbleDestinationConfig::documentSettingKey(),
                                     QString::fromUtf8(QJsonDocument(document).toJson(QJsonDocument::Compact))),
                     qPrintable(seed.lastError()));
            QVERIFY2(seed.setSetting(validKey, QStringLiteral("valid-token")), qPrintable(seed.lastError()));
            QVERIFY2(seed.setSetting(discardedKey, QStringLiteral("discarded-token")), qPrintable(seed.lastError()));
            QVERIFY2(seed.setSetting(unrelatedKey, QStringLiteral("keep-note")), qPrintable(seed.lastError()));
            QVERIFY2(seed.setSetting(tokenShapedUnrelatedKey, QStringLiteral("keep-backup-token")),
                     qPrintable(seed.lastError()));
            QVERIFY2(seed.setSetting(QStringLiteral("listenbrainz.token"), QStringLiteral("official-token")),
                     qPrintable(seed.lastError()));
            QObject flushContext;
            bool committed = false;
            seed.settingsMirror()->flush(&flushContext, [&committed](bool ok) { committed = ok; });
            QVERIFY(QTest::qWaitFor([&committed] { return committed; }, 10000));
            QSignalSpy stoppedSpy(seed.settingsMirror().get(), &SettingsMirror::stopped);
            seed.settingsMirror()->stop();
            QVERIFY(stoppedSpy.count() > 0 || stoppedSpy.wait(10000));
            QCoreApplication::processEvents();
        }

        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        const ScrobbleDestinationSet loaded = core.scrobbleDestinations();
        QVERIFY(loaded.find(validId) != nullptr);
        QVERIFY(loaded.find(discardedId) == nullptr);
        QCOMPARE(core.database()->setting(validKey), QStringLiteral("valid-token"));
        QCOMPARE(core.database()->setting(discardedKey), QString());
        QCOMPARE(core.database()->setting(unrelatedKey), QStringLiteral("keep-note"));
        QCOMPARE(core.database()->setting(tokenShapedUnrelatedKey), QStringLiteral("keep-backup-token"));
        QCOMPARE(core.database()->setting(QStringLiteral("listenbrainz.token")), QStringLiteral("official-token"));

        QObject flushContext;
        bool flushed = false;
        core.database()->settingsMirror()->flush(&flushContext, [&flushed](bool ok) { flushed = ok; });
        QVERIFY(QTest::qWaitFor([&flushed] { return flushed; }, 10000));

        Database inspect(QStringLiteral("appcore-scrobble-inspect-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        QVERIFY2(inspect.openReadOnly(databasePath), qPrintable(inspect.lastError()));
        QCOMPARE(inspect.setting(validKey), QStringLiteral("valid-token"));
        QCOMPARE(inspect.setting(discardedKey), QString());
        QCOMPARE(inspect.setting(unrelatedKey), QStringLiteral("keep-note"));
        QCOMPARE(inspect.setting(tokenShapedUnrelatedKey), QStringLiteral("keep-backup-token"));
        QCOMPARE(inspect.setting(QStringLiteral("listenbrainz.token")), QStringLiteral("official-token"));
    }

    void appCorePreservesScrobbleTokensForUnparseableDocument()
    {
        const QString firstId = QStringLiteral("99999999-9999-4999-8999-999999999999");
        const QString secondId = QStringLiteral("aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa");
        const QString firstKey = ScrobbleDestinationConfig::tokenSettingKey(firstId);
        const QString secondKey = ScrobbleDestinationConfig::tokenSettingKey(secondId);
        const QString databasePath = QDir(m_stateRoot.filePath(QString::fromLatin1(QTest::currentTestFunction())))
                                         .filePath(QStringLiteral("data/library.sqlite"));
        {
            Database seed(QStringLiteral("appcore-scrobble-malformed-seed-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
            QVERIFY2(seed.open(databasePath), qPrintable(seed.lastError()));
            QVERIFY2(seed.setSetting(ScrobbleDestinationConfig::documentSettingKey(), QStringLiteral("not json")),
                     qPrintable(seed.lastError()));
            QVERIFY2(seed.setSetting(firstKey, QStringLiteral("first-token")), qPrintable(seed.lastError()));
            QVERIFY2(seed.setSetting(secondKey, QStringLiteral("second-token")), qPrintable(seed.lastError()));
            QObject flushContext;
            bool committed = false;
            seed.settingsMirror()->flush(&flushContext, [&committed](bool ok) { committed = ok; });
            QVERIFY(QTest::qWaitFor([&committed] { return committed; }, 10000));
            QSignalSpy stoppedSpy(seed.settingsMirror().get(), &SettingsMirror::stopped);
            seed.settingsMirror()->stop();
            QVERIFY(stoppedSpy.count() > 0 || stoppedSpy.wait(10000));
            QCoreApplication::processEvents();
        }

        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        const ScrobbleDestinationSet loaded = core.scrobbleDestinations();
        QCOMPARE(loaded.items.size(), 2);
        QCOMPARE(core.database()->setting(firstKey), QStringLiteral("first-token"));
        QCOMPARE(core.database()->setting(secondKey), QStringLiteral("second-token"));
    }

    void playerBarAlbumArtShowsWhereverTheSidebarDoesNot()
    {
        // The bar's own artwork is the only artwork a view without the right
        // sidebar has. isHidden(), not isVisible(): the window is never shown,
        // so nothing here is visible in the screen sense.
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;

        for (const MainView view : {MainView::LibraryPanels, MainView::LibraryMusicExplorer}) {
            window.switchMainView(view);
            QVERIFY(window.m_playerBar->m_albumArt->isHidden());
        }
        for (const MainView view : {MainView::LibraryFileExplorer, MainView::FreeRoamFileExplorer,
                                    MainView::Search, MainView::Queue, MainView::Playlist}) {
            window.switchMainView(view);
            QVERIFY(!window.m_playerBar->m_albumArt->isHidden());
        }
    }

    void albumArtBoxesShowTheFallbackBeforeAnyTrackPlays()
    {
        // With no track, the player bar's box and the sidebar's pane carry the
        // fallback artwork from the first paint. A label with no pixmap and no
        // text is a bare gap in the bar, which is what an owner that only sets
        // art on track changes leaves behind: the first resize of a sourceless
        // AlbumArtView must not wipe the placeholder either.
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        window.resize(1440, 900);
        window.show();
        QCoreApplication::processEvents();

        QVERIFY(!window.m_playerBar->m_albumArt->pixmap().isNull());
        QVERIFY(!window.m_rightSidebar->m_albumArt->pixmap().isNull());

        AlbumArtView bare;
        bare.setText(QStringLiteral("placeholder"));
        bare.resize(40, 40);
        QCoreApplication::processEvents();
        QCOMPARE(bare.text(), QStringLiteral("placeholder"));
    }

    // A cover that fails to decode clears the box instead of leaving the
    // previous track's art on screen.
    void albumArtClearsWhenTheNewCoverCannotBeDecoded()
    {
        AlbumArtView view;
        view.resize(120, 120);
        QImage art(40, 40, QImage::Format_RGB32);
        art.fill(qRgb(10, 20, 30));
        view.setSourceImage(art);
        QTRY_VERIFY_WITH_TIMEOUT(!view.pixmap().isNull(), 5000);

        const QString broken = m_stateRoot.filePath(QStringLiteral("broken-cover.jpg"));
        QFile file(broken);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("not an image"), qint64{12});
        file.close();
        view.setSourcePath(broken);
        QTRY_VERIFY_WITH_TIMEOUT(view.pixmap().isNull(), 5000);
    }

    void radioUiStateSurvivesWindowRebuild()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        core.player()->resetQueue(syntheticQueueTracks(3), 1, 3);
        core.setRadioLoading(true);
        coreRuntime.showWindow();
        QVERIFY(coreRuntime.window() != nullptr);

        core.player()->setRadioActive(true);
        QVERIFY(coreRuntime.drain());
        QVERIFY(coreRuntime.window()->m_playerBar->m_radioActive);
        QVERIFY(coreRuntime.window()->m_playerBar->m_radio->isChecked());

        coreRuntime.releaseWindow();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCoreApplication::processEvents();
        QVERIFY(coreRuntime.window() == nullptr);
        core.player()->injectTracks(syntheticQueueTracks(4).mid(3));
        core.player()->setShuffleMode(ShuffleMode::Queue);
        const QStringList liveQueue = trackPaths(core.player()->queue());
        const QString identity = core.queueSession()->queueId();

        coreRuntime.showWindow();
        QVERIFY(coreRuntime.window() != nullptr);
        QVERIFY(coreRuntime.window()->m_playerBar->m_radioActive);
        QCOMPARE(trackPaths(core.player()->queue()), liveQueue);
        QCOMPARE(core.player()->queueIndex(), 1);
        QCOMPARE(core.player()->playNextInsertIndex(), 3);
        QCOMPARE(core.player()->shuffleMode(), ShuffleMode::Queue);
        QCOMPARE(core.queueSession()->queueId(), identity);
        QCOMPARE(coreRuntime.window()->m_queueStore->tracks().size(), 4);
        QVERIFY(coreRuntime.window()->m_playerBar->m_radio->isChecked());
        QVERIFY(coreRuntime.window()->m_playerBar->m_radio->isVisible());
        QVERIFY(coreRuntime.window()->m_playerBar->m_stopRadioAction->isEnabled());
        QVERIFY(coreRuntime.window()->m_radioProgress->isVisible());

        core.stopRadio();
        coreRuntime.releaseWindow();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCoreApplication::processEvents();
    }

    void failedMixPreservesActiveRadioRefill()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        Track current;
        current.path = QStringLiteral("/radio-current.flac");
        core.player()->resetQueue({current}, 0);

        TrackScorer::Candidate candidate;
        candidate.path = QStringLiteral("/unresolvable-radio-candidate.flac");
        candidate.songKey = QStringLiteral("song:unresolvable-radio-candidate");
        candidate.artistFolded = QStringLiteral("radio-artist");
        candidate.albumKey = QStringLiteral("radio-album");
        core.m_radioSession = std::make_unique<RadioSession>(
            QVector<TrackScorer::Candidate>{candidate}, QHash<QString, TrackScorer::Affinity>{},
            QHash<QString, double>{}, 30, QDateTime::currentSecsSinceEpoch());
        core.m_radioSessionKind = QStringLiteral("seeded");
        core.player()->setRadioActive(true);

        core.appendRadioBatch(1);
        QVERIFY(core.m_radioTopUpInProgress);
        std::optional<AppCore::RadioStartOutcome> mixOutcome;
        AppCore::RadioStartHooks hooks;
        hooks.finished = [&mixOutcome](AppCore::RadioStartOutcome outcome) { mixOutcome = outcome; };
        QVERIFY(core.startMix(QStringLiteral("rediscovery"), hooks));
        QVERIFY(core.player()->radioActive());
        QVERIFY(core.m_radioSession != nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(mixOutcome.has_value(), 10000);
        QCOMPARE(*mixOutcome, AppCore::RadioStartOutcome::Unavailable);
        QVERIFY(core.player()->radioActive());
        QVERIFY(core.m_radioSession != nullptr);

        QTRY_VERIFY_WITH_TIMEOUT(!core.m_radioTopUpInProgress, 10000);
        QVERIFY(core.player()->radioActive());
        QVERIFY(core.m_radioSession != nullptr);
        QCOMPARE(core.player()->queue().first().path, current.path);
        core.stopRadio();
    }

    void failedMixDoesNotCancelPendingSeededStart()
    {
        QTemporaryDir libraryRoot;
        QVERIFY(libraryRoot.isValid());

        Track seed;
        seed.path = libraryRoot.filePath(QStringLiteral("seed.wav"));
        seed.parentDir = libraryRoot.path();
        seed.filename = QStringLiteral("seed.wav");
        seed.title = QStringLiteral("Seed");
        seed.artistName = QStringLiteral("Seed Artist");
        seed.albumArtistName = seed.artistName;
        seed.albumTitle = QStringLiteral("Seed Album");
        seed.durationMs = 1000;
        seed.fileSize = 1;
        seed.fileMtime = 1;
        seed.codec = QStringLiteral("wav");
        QVERIFY(writeSilentWav(seed.path));

        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        QVERIFY2(core.database()->upsertTrack(seed), qPrintable(core.database()->lastError()));
        core.database()->setSetting(QStringLiteral("radio.batchSize"), QStringLiteral("1"));
        QVERIFY(core.startRadio(seed.path));
        QVERIFY(core.player()->radioActive());
        std::optional<AppCore::RadioStartOutcome> mixOutcome;
        AppCore::RadioStartHooks hooks;
        hooks.finished = [&mixOutcome](AppCore::RadioStartOutcome outcome) { mixOutcome = outcome; };
        QVERIFY(core.startMix(QStringLiteral("rediscovery"), hooks));
        QTRY_VERIFY_WITH_TIMEOUT(mixOutcome.has_value(), 10000);
        QCOMPARE(*mixOutcome, AppCore::RadioStartOutcome::Unavailable);

        QTRY_VERIFY_WITH_TIMEOUT(core.m_radioSession != nullptr, 10000);
        QVERIFY(core.player()->radioActive());
        QCOMPARE(core.player()->queue().first().path, seed.path);
        core.stopRadio();
        core.player()->stop();
    }

    void mpdMusicDirectoryFallsBackToConfigFiles()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        QVERIFY(QDir(root.path()).mkpath(QStringLiteral("xdg/mpd")));
        const auto writeConfig = [](const QString &path, const QString &musicDirectory) {
            QFile file(path);
            if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) return false;
            const QByteArray line = QStringLiteral("music_directory \"%1\"\n").arg(musicDirectory).toUtf8();
            return file.write(line) == line.size();
        };
        const QString defaultConfig = root.filePath(QStringLiteral("xdg/mpd/mpd.conf"));
        const QString configuredConfig = root.filePath(QStringLiteral("configured.conf"));
        QVERIFY(writeConfig(defaultConfig, QStringLiteral("/srv/mpd-default")));
        QVERIFY(writeConfig(configuredConfig, QStringLiteral("/srv/mpd-configured")));

        const bool hadXdgConfigHome = qEnvironmentVariableIsSet("XDG_CONFIG_HOME");
        const QByteArray previousXdgConfigHome = qgetenv("XDG_CONFIG_HOME");
        qputenv("XDG_CONFIG_HOME", QDir(root.path()).filePath(QStringLiteral("xdg")).toUtf8());
        const auto restoreXdgConfigHome = qScopeGuard([hadXdgConfigHome, previousXdgConfigHome] {
            if (hadXdgConfigHome) qputenv("XDG_CONFIG_HOME", previousXdgConfigHome);
            else qunsetenv("XDG_CONFIG_HOME");
        });

        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        QCOMPARE(window.mpdMusicDirectory(), QStringLiteral("/srv/mpd-default"));
        QVERIFY(window.m_librarySettings->setSetting(QStringLiteral("mpd.configPath"), configuredConfig));
        QCOMPARE(window.mpdMusicDirectory(), QStringLiteral("/srv/mpd-configured"));
        QVERIFY(window.m_librarySettings->setSetting(QStringLiteral("mpd.musicDirectory"),
                                                    QStringLiteral("/srv/mpd-setting")));
        QCOMPARE(window.mpdMusicDirectory(), QStringLiteral("/srv/mpd-setting"));
    }

    void failedRadioStartsDoNotCreateSnapshots()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        Track current;
        current.path = QStringLiteral("/failed-radio-start.flac");
        window.m_player->resetQueue({current}, 0);
        QVERIFY(coreRuntime.drain());
        const QString queueId = window.m_queueSnapshotStore->queueId();
        QVERIFY(!queueId.isEmpty());

        window.startMix(QStringLiteral("rediscovery"));
        QVERIFY(coreRuntime.drain());
        QTRY_VERIFY_WITH_TIMEOUT(!core.radioLoading(), 10000);
        QTRY_COMPARE_WITH_TIMEOUT(window.statusBar()->currentMessage(),
                                  QStringLiteral("Not enough listening data for this mix yet"), 10000);
        window.startArtistRadio(QStringLiteral("Missing Artist"));
        QVERIFY(coreRuntime.drain());
        QTRY_VERIFY_WITH_TIMEOUT(!core.radioLoading(), 10000);

        QTRY_COMPARE(window.m_player->queue().size(), 1);
        QTRY_COMPARE(window.m_player->queue().first().path, current.path);
        QCOMPARE(window.m_queueSnapshotStore->queueId(), queueId);
        QCOMPARE(window.loadQueueSnapshotsRoot().value(QStringLiteral("radioBacklog")).toArray().size(), 0);
        QVERIFY(!core.player()->radioActive());
    }

    void repairsMissingRestoredFreeRoamDirectory()
    {
        QTemporaryDir browsingRoot;
        QVERIFY(browsingRoot.isValid());
        const QString missing = browsingRoot.filePath(QStringLiteral("gone"));

        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        QJsonObject stored{
            {QStringLiteral("freeRoamDirectory"), missing},
            {QStringLiteral("unrelated"), QStringLiteral("preserved")},
        };
        core.settings()->setSetting(QStringLiteral("mainWindow.view"),
                                    QString::fromUtf8(QJsonDocument(stored).toJson(QJsonDocument::Compact)));

        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        const QString expectedHome = MainWindow::browsableDirectoryPath(QDir::homePath());
        const QString expected = expectedHome.isEmpty()
            ? MainWindow::browsableDirectoryPath(QDir::rootPath())
            : expectedHome;
        QCOMPARE(window.m_freeRoamDirectory, expected);

        const QJsonObject repaired = QJsonDocument::fromJson(
            core.settings()->setting(QStringLiteral("mainWindow.view")).toUtf8()).object();
        QCOMPARE(repaired.value(QStringLiteral("freeRoamDirectory")).toString(), expected);
        QCOMPARE(repaired.value(QStringLiteral("unrelated")).toString(), QStringLiteral("preserved"));
    }

    void repairsToRootWhenHomeIsNotBrowsable()
    {
        QTemporaryDir browsingRoot;
        QVERIFY(browsingRoot.isValid());
        const QString missingHome = browsingRoot.filePath(QStringLiteral("missing-home"));
        const QString stale = browsingRoot.filePath(QStringLiteral("stale"));

        const bool hadHome = qEnvironmentVariableIsSet("HOME");
        const QByteArray oldHome = qgetenv("HOME");
        const auto restoreHome = qScopeGuard([hadHome, oldHome] {
            if (hadHome) {
                qputenv("HOME", oldHome);
            } else {
                qunsetenv("HOME");
            }
        });
        qputenv("HOME", missingHome.toUtf8());
        QCOMPARE(QDir::homePath(), missingHome);

        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        QJsonObject stored{
            {QStringLiteral("freeRoamDirectory"), stale},
            {QStringLiteral("unrelated"), QStringLiteral("preserved")},
        };
        core.settings()->setSetting(QStringLiteral("mainWindow.view"),
                                    QString::fromUtf8(QJsonDocument(stored).toJson(QJsonDocument::Compact)));

        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        const QString expected = MainWindow::browsableDirectoryPath(QDir::rootPath());
        QVERIFY(!expected.isEmpty());
        QCOMPARE(window.m_freeRoamDirectory, expected);
        const QJsonObject repaired = QJsonDocument::fromJson(
            core.settings()->setting(QStringLiteral("mainWindow.view")).toUtf8()).object();
        QCOMPARE(repaired.value(QStringLiteral("freeRoamDirectory")).toString(), expected);
        QCOMPARE(repaired.value(QStringLiteral("unrelated")).toString(), QStringLiteral("preserved"));
    }

    void invalidFreeRoamRequestsPreserveLocationAndState()
    {
        QTemporaryDir browsingRoot;
        QVERIFY(browsingRoot.isValid());
        const QString valid = QDir::cleanPath(browsingRoot.path());
        QFile file(browsingRoot.filePath(QStringLiteral("track.flac")));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.close();

        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        window.setFreeRoamDirectory(valid);
        FileExplorerView *explorer = window.ensureFreeRoamFileExplorer();
        const QString stored = core.settings()->setting(QStringLiteral("mainWindow.view"));

        const QStringList invalid{
            QString(),
            browsingRoot.filePath(QStringLiteral("missing")),
            file.fileName(),
        };
        for (const QString &path : invalid) {
            window.setFreeRoamDirectory(path);
            QCOMPARE(window.m_freeRoamDirectory, valid);
            QCOMPARE(explorer->currentDirectory(), valid);
            QCOMPARE(core.settings()->setting(QStringLiteral("mainWindow.view")), stored);
        }
    }

    void unreadableFreeRoamRequestPreservesLocationAndState()
    {
        QTemporaryDir browsingRoot;
        QVERIFY(browsingRoot.isValid());
        const QString unreadable = browsingRoot.filePath(QStringLiteral("unreadable"));
        QVERIFY(QDir().mkdir(unreadable));
        QVERIFY(QFile::setPermissions(unreadable, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QVERIFY(QFile::setPermissions(unreadable, QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        if (QDir(unreadable).isReadable()) {
            QSKIP("QDir reports the permission-restricted fixture as readable in this environment");
        }

        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        QJsonObject stored{
            {QStringLiteral("freeRoamDirectory"), unreadable},
            {QStringLiteral("unrelated"), QStringLiteral("preserved")},
        };
        core.settings()->setSetting(QStringLiteral("mainWindow.view"),
                                    QString::fromUtf8(QJsonDocument(stored).toJson(QJsonDocument::Compact)));

        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        const QString expectedHome = MainWindow::browsableDirectoryPath(QDir::homePath());
        const QString expected = expectedHome.isEmpty()
            ? MainWindow::browsableDirectoryPath(QDir::rootPath())
            : expectedHome;
        QCOMPARE(window.m_freeRoamDirectory, expected);
        const QJsonObject repaired = QJsonDocument::fromJson(
            core.settings()->setting(QStringLiteral("mainWindow.view")).toUtf8()).object();
        QCOMPARE(repaired.value(QStringLiteral("freeRoamDirectory")).toString(), expected);
        QCOMPARE(repaired.value(QStringLiteral("unrelated")).toString(), QStringLiteral("preserved"));

        window.setFreeRoamDirectory(browsingRoot.path());
        const QString current = window.m_freeRoamDirectory;
        const QString storedSettings = core.settings()->setting(QStringLiteral("mainWindow.view"));
        window.setFreeRoamDirectory(unreadable);
        QCOMPARE(window.m_freeRoamDirectory, current);
        QCOMPARE(core.settings()->setting(QStringLiteral("mainWindow.view")), storedSettings);
    }

    void fileExplorerUpButtonIsAccessibleAndNavigates()
    {
        QTemporaryDir browsingRoot;
        QVERIFY(browsingRoot.isValid());
        const QString child = browsingRoot.filePath(QStringLiteral("child"));
        QVERIFY(QDir().mkdir(child));

        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        window.setFreeRoamDirectory(child);
        FileExplorerView *explorer = window.ensureFreeRoamFileExplorer();
        auto *up = explorer->findChild<QToolButton *>(QStringLiteral("FileExplorerUpButton"));
        QVERIFY(up != nullptr);
        QCOMPARE(up->text(), QString());
        QCOMPARE(up->focusPolicy(), Qt::NoFocus);
        QCOMPARE(up->toolTip(), QStringLiteral("Go up one directory"));
        QCOMPARE(up->accessibleName(), QStringLiteral("Go up one directory"));
        QVERIFY(!up->icon().isNull());

        QTest::mouseClick(up, Qt::LeftButton);
        QCOMPARE(explorer->currentDirectory(), QDir::cleanPath(browsingRoot.path()));
    }

    void playerBarControlsLeaveKeyboardFocusInTheView()
    {
        QWidget host;
        auto *layout = new QVBoxLayout(&host);
        auto *view = new QLineEdit(&host);
        auto *bar = new PlayerBar(&host);
        layout->addWidget(view);
        layout->addWidget(bar);
        host.show();
        QVERIFY(QTest::qWaitForWindowExposed(&host));
        view->setFocus();
        QCOMPARE(host.focusWidget(), view);

        bar->m_progress->setRange(0, 100);
        bar->m_progress->setEnabled(true);
        for (QWidget *control : {static_cast<QWidget *>(bar->m_previous), static_cast<QWidget *>(bar->m_playPause),
                                 static_cast<QWidget *>(bar->m_next), static_cast<QWidget *>(bar->m_progress),
                                 static_cast<QWidget *>(bar->m_repeat), static_cast<QWidget *>(bar->m_shuffle)}) {
            QTest::mouseClick(control, Qt::LeftButton);
            QCOMPARE(host.focusWidget(), view);
        }
        // Tab still reaches the transport controls, and Space activates them.
        QSignalSpy previous(bar, &PlayerBar::previousRequested);
        for (int step = 0; step < 4 && host.focusWidget() != bar->m_previous; ++step) {
            QTest::keyClick(host.focusWidget(), Qt::Key_Tab);
        }
        QCOMPARE(host.focusWidget(), bar->m_previous);
        QTest::keyClick(bar->m_previous, Qt::Key_Space);
        QCOMPARE(previous.count(), 1);
    }

    void incompatibleExtensionShowsUpdateReason()
    {
        ExtensionsDialog dialog(nullptr);
        ExtensionStatus ext;
        ext.id = ext.name = QStringLiteral("example.fixture");
        ext.state = ExtensionStatus::State::NeedsUpdate;
        ext.lastError = QStringLiteral("unsupported_protocol");
        ext.missingRequirements = {QStringLiteral("protocol-2")};
        dialog.m_extensions = {ext};
        dialog.m_table->setRowCount(1);
        dialog.m_table->selectRow(0);
        dialog.updateInspector();
        dialog.updateActions();
        QCOMPARE(dialog.m_detailStatusPill->text(), QStringLiteral("Needs an update"));
        QVERIFY(dialog.m_detailActivity->text().contains(QStringLiteral("unsupported_protocol")));
        QVERIFY(dialog.m_detailActivity->text().contains(QStringLiteral("protocol-2")));
        QVERIFY(dialog.m_enable->isHidden());
        QVERIFY(!dialog.m_updateBtn->isEnabled());
    }

    void crashedExtensionCanBeReenabledInOneStep()
    {
        ExtensionsDialog dialog(nullptr);
        ExtensionStatus crashed;
        crashed.id = QStringLiteral("example.fixture");
        crashed.name = QStringLiteral("Fixture extension");
        crashed.version = QStringLiteral("1.0");
        crashed.state = ExtensionStatus::State::Crashed;
        dialog.m_extensions = {crashed};
        dialog.m_table->setRowCount(1);
        dialog.m_table->setItem(0, 0, new QTableWidgetItem(crashed.name));
        dialog.m_table->selectRow(0);
        dialog.updateActions();
        QVERIFY(dialog.m_enable->isEnabled());
        QCOMPARE(dialog.m_enable->text(), QStringLiteral("Re-enable"));

        ExtensionStatus refused = crashed;
        refused.state = ExtensionStatus::State::Refused;
        dialog.m_extensions = {refused};
        dialog.updateActions();
        QVERIFY(dialog.m_enable->isEnabled());
        QCOMPARE(dialog.m_enable->text(), QStringLiteral("Re-enable"));

        ExtensionStatus ready = crashed;
        ready.state = ExtensionStatus::State::Ready;
        dialog.m_extensions = {ready};
        dialog.updateActions();
        QVERIFY(!dialog.m_enable->isEnabled());
        QCOMPARE(dialog.m_enable->text(), QStringLiteral("Enable"));
    }

    void stoppedExtensionActionsStayAvailable()
    {
        const QString stateRoot = qEnvironmentVariable("MUZAITEN_STATE_ROOT");
        QVERIFY(!stateRoot.isEmpty());
        const QString manifestDir = QDir(stateRoot).filePath(QStringLiteral("data/extensions"));
        QVERIFY(QDir().mkpath(manifestDir));
        const QString fixture = QFileInfo(QDir(QCoreApplication::applicationDirPath())
            .filePath(QStringLiteral("../../tests/fixtures/extension_fixture.py"))).canonicalFilePath();
        QVERIFY2(QFileInfo(fixture).isExecutable(), qPrintable(fixture));
        const QString executable = QDir(manifestDir).filePath(QStringLiteral("extension_fixture.py"));
        QVERIFY(QFile::copy(fixture, executable));
        QVERIFY(QFile::setPermissions(executable, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const QString id = QStringLiteral("example.fixture");
        const QJsonObject manifest{
            {QStringLiteral("manifest_version"), 1}, {QStringLiteral("id"), id},
            {QStringLiteral("name"), QStringLiteral("A&B fixture")},
            {QStringLiteral("version"), QStringLiteral("1.0")},
            {QStringLiteral("executable"), executable},
            {QStringLiteral("args"), QJsonArray{QStringLiteral("--id"), id}},
            {QStringLiteral("protocol_versions"), QJsonArray{1}},
            {QStringLiteral("capabilities"), QJsonArray{QStringLiteral("actions"), QStringLiteral("media.resolve"), QStringLiteral("playback.report")}},
            {QStringLiteral("actions"), QJsonArray{QJsonObject{
                {QStringLiteral("id"), QStringLiteral("fixture")},
                {QStringLiteral("label"), QStringLiteral("Run & fixture")},
                {QStringLiteral("placement"), QStringLiteral("extensions-menu")},
                {QStringLiteral("input"), QStringLiteral("none")}}}}};
        QFile file(QDir(manifestDir).filePath(id + QStringLiteral(".extension.json")));
        QVERIFY(file.open(QIODevice::WriteOnly));
        const QByteArray bytes = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
        QCOMPARE(file.write(bytes), bytes.size());
        file.close();

        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        AppCore &core = coreRuntime.core();
        QTRY_VERIFY(core.extensionHost()->handleIpc(QStringLiteral("extensions-status"), {})
            .value(QStringLiteral("storage_ready")).toBool());
        QVERIFY(core.extensionHost()->setEnabled(id, true));
        QCOMPARE(core.extensionHost()->extensions().first().state, ExtensionStatus::State::Stopped);

        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        ExtensionsDialog dialog(coreRuntime.client(), &window);
        QTRY_VERIFY(dialog.m_action->isEnabled());
        QVERIFY(!dialog.m_extensions.isEmpty());
        QCOMPARE(dialog.m_extensions.first().state, ExtensionStatus::State::Stopped);

        QMenu *extensionsMenu = nullptr;
        for (QAction *action : window.m_playerBar->m_menuBar->actions()) {
            if (action->text() == QStringLiteral("Extensions")) {
                extensionsMenu = action->menu();
                break;
            }
        }
        QVERIFY(extensionsMenu != nullptr);
        emit window.m_playerBar->extensionsMenuAboutToShow();
        QTRY_VERIFY([&] {
            for (QAction *action : extensionsMenu->actions()) {
                if (action->text().contains(QStringLiteral("Run && fixture"))) return true;
            }
            return false;
        }());

        QAction *invoke = nullptr;
        for (QAction *action : extensionsMenu->actions()) {
            if (action->text().contains(QStringLiteral("Run && fixture"))) {
                invoke = action;
                break;
            }
        }
        QVERIFY(invoke != nullptr);
        QCOMPARE(invoke->text(), QStringLiteral("A&&B fixture: Run && fixture"));
        invoke->trigger();
        QTRY_COMPARE(core.extensionHost()->extensions().first().state, ExtensionStatus::State::Ready);
    }

    void playerBarGraysVolumeWhenControlIsDisabled()
    {
        PlayerBar bar;
        QVERIFY(bar.m_volumeButton != nullptr);
        QVERIFY(bar.m_volumeButton->isEnabled());
        QCOMPARE(bar.m_volumeButton->toolTip(), QStringLiteral("Volume"));

        bar.setVolumeControlEnabled(false);
        QVERIFY(!bar.m_volumeButton->isEnabled());
        QCOMPARE(bar.m_volumeButton->toolTip(), QStringLiteral("Volume disabled by the output profile"));

        bar.setVolumeControlEnabled(true);
        QVERIFY(bar.m_volumeButton->isEnabled());
        QCOMPARE(bar.m_volumeButton->toolTip(), QStringLiteral("Volume"));
    }

    void stopAfterDialogUsesExactRangesAndModes()
    {
        StopAfterDialog dialog;
        QCOMPARE(dialog.windowTitle(), QStringLiteral("Stop after"));
        auto *condition = dialog.findChild<QComboBox *>(QStringLiteral("StopAfterCondition"));
        auto *value = dialog.findChild<QSpinBox *>(QStringLiteral("StopAfterValue"));
        auto *buttons = dialog.findChild<QDialogButtonBox *>();
        QVERIFY(condition != nullptr);
        QVERIFY(value != nullptr);
        QVERIFY(buttons != nullptr);
        QCOMPARE(condition->count(), 2);
        QCOMPARE(condition->itemText(0), QStringLiteral("Minutes"));
        QCOMPARE(condition->itemText(1), QStringLiteral("Songs"));
        QCOMPARE(value->minimum(), 1);
        QCOMPARE(value->maximum(), 1440);
        QCOMPARE(value->value(), 60);
        QVERIFY(buttons->button(QDialogButtonBox::Ok) != nullptr);
        QVERIFY(buttons->button(QDialogButtonBox::Cancel) != nullptr);
        QCOMPARE(dialog.mode(), StopAfterDialog::Mode::Minutes);

        condition->setCurrentIndex(1);
        QCOMPARE(value->minimum(), 1);
        QCOMPARE(value->maximum(), 999);
        QCOMPARE(value->value(), 5);
        QCOMPARE(dialog.mode(), StopAfterDialog::Mode::Songs);

        condition->setCurrentIndex(0);
        QCOMPARE(value->minimum(), 1);
        QCOMPARE(value->maximum(), 1440);
        QCOMPARE(value->value(), 60);
        QCOMPARE(dialog.mode(), StopAfterDialog::Mode::Minutes);
    }

    void playerBarStopAfterMenuAndIndicatorUseSettledUi()
    {
        PlayerBar bar;
        QMenu *playbackMenu = nullptr;
        for (QAction *action : bar.m_menuBar->actions()) {
            if (action->text() == QStringLiteral("Playback")) {
                playbackMenu = action->menu();
                break;
            }
        }
        QVERIFY(playbackMenu != nullptr);
        QMenu *stopAfterMenu = nullptr;
        for (QAction *action : playbackMenu->actions()) {
            if (action->text() == QStringLiteral("Stop after")) {
                stopAfterMenu = action->menu();
                break;
            }
        }
        QVERIFY(stopAfterMenu != nullptr);

        QStringList labels;
        for (QAction *action : stopAfterMenu->actions()) {
            labels.append(action->isSeparator() ? QStringLiteral("<separator>") : action->text());
        }
        QCOMPARE(labels, (QStringList{
            QStringLiteral("15 minutes"),
            QStringLiteral("30 minutes"),
            QStringLiteral("1 hour"),
            QStringLiteral("2 hours"),
            QStringLiteral("<separator>"),
            QStringLiteral("Current song"),
            QStringLiteral("3 songs"),
            QStringLiteral("5 songs"),
            QStringLiteral("10 songs"),
            QStringLiteral("<separator>"),
            QStringLiteral("Custom…"),
            QStringLiteral("<separator>"),
            QStringLiteral("Cancel Stop after"),
        }));
        QCOMPARE(bar.m_stopAfterCancelAction, stopAfterMenu->actions().last());
        QVERIFY(!stopAfterMenu->actions().last()->isVisible());
        QCOMPARE(bar.m_stopAfterIndicator->toolButtonStyle(), Qt::ToolButtonTextOnly);

        QLayout *rootLayout = bar.layout();
        QVERIFY(rootLayout != nullptr);
        QLayout *controlsLayout = rootLayout->itemAt(1)->layout();
        QVERIFY(controlsLayout != nullptr);
        const int indicatorIndex = controlsLayout->indexOf(bar.m_stopAfterIndicator);
        const int volumeIndex = controlsLayout->indexOf(bar.m_volumeButton);
        QVERIFY(indicatorIndex >= 1);
        QCOMPARE(volumeIndex, indicatorIndex + 1);
        QVERIFY(controlsLayout->itemAt(indicatorIndex - 1)->layout() != nullptr);
        QLayout *progressLayout = controlsLayout->itemAt(indicatorIndex - 1)->layout();
        QVERIFY(progressLayout->itemAt(1)->layout() != nullptr);
        QCOMPARE(progressLayout->itemAt(1)->layout()->indexOf(bar.m_stopAfterIndicator), -1);
        QCOMPARE(bar.m_elapsed->contextMenuPolicy(), Qt::CustomContextMenu);
        QCOMPARE(bar.m_progress->contextMenuPolicy(), Qt::CustomContextMenu);
        QCOMPARE(bar.m_duration->contextMenuPolicy(), Qt::CustomContextMenu);

        QSignalSpy cancelRequested(&bar, &PlayerBar::stopAfterCancelRequested);
        PlayerCore::StopAfterStatus deadline;
        deadline.mode = PlayerCore::StopAfterMode::Deadline;
        deadline.remainingMs = 1'799'000;
        bar.setStopAfterStatus(deadline);
        QCOMPARE(bar.m_stopAfterIndicator->text(), QStringLiteral("Stop after 29:59"));
        QVERIFY(!bar.m_stopAfterIndicator->isHidden());
        QCOMPARE(bar.m_stopAfterIndicator->toolTip(), QStringLiteral("Cancel Stop after"));
        QVERIFY(bar.m_stopAfterIndicator->accessibleName().isEmpty());
        const int renderedTextWidth = QFontMetrics(bar.m_stopAfterIndicator->font())
            .horizontalAdvance(bar.m_stopAfterIndicator->text());
        QVERIFY(bar.m_stopAfterIndicator->sizeHint().width() > renderedTextWidth);
        QVERIFY(bar.m_stopAfterIndicator->minimumWidth() >= bar.m_stopAfterIndicator->sizeHint().width());
        const int deadlineMinimumWidth = bar.m_stopAfterIndicator->minimumWidth();
        QVERIFY(stopAfterMenu->actions().last()->isVisible());
        bar.m_stopAfterIndicator->click();
        QCOMPARE(cancelRequested.count(), 1);

        PlayerCore::StopAfterStatus currentSong;
        currentSong.mode = PlayerCore::StopAfterMode::NaturalCompletions;
        currentSong.remainingCompletions = 1;
        bar.setStopAfterStatus(currentSong);
        QCOMPARE(bar.m_stopAfterIndicator->text(), QStringLiteral("Stop after current song"));
        QVERIFY(bar.m_stopAfterIndicator->accessibleName().isEmpty());
        QVERIFY(bar.m_stopAfterIndicator->minimumWidth() >= deadlineMinimumWidth);

        currentSong.remainingCompletions = 3;
        bar.setStopAfterStatus(currentSong);
        QCOMPARE(bar.m_stopAfterIndicator->text(), QStringLiteral("Stop after 3 songs"));
        QVERIFY(bar.m_stopAfterIndicator->accessibleName().isEmpty());
        QVERIFY(bar.m_stopAfterIndicator->minimumWidth() >= deadlineMinimumWidth);

        bar.setStopAfterStatus({});
        QVERIFY(bar.m_stopAfterIndicator->isHidden());
        QCOMPARE(bar.m_stopAfterIndicator->minimumWidth(), 0);
        QVERIFY(bar.m_stopAfterIndicator->accessibleName().isEmpty());
        QVERIFY(!stopAfterMenu->actions().last()->isVisible());
    }

    void stopAfterDoesNotEnterSavedQueueOrPlaybackJson()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        Track track;
        track.path = QStringLiteral("/temporary/stop-after.wav");
        track.title = QStringLiteral("Stop after test");
        window.m_player->resetQueue({track}, 0);
        QVERIFY(coreRuntime.drain());
        window.m_player->armStopAfterCompletions(3);
        QVERIFY(coreRuntime.drain());
        window.saveQueueState();
        QVERIFY(coreRuntime.drain());
        window.savePlaybackState(true);
        QVERIFY(coreRuntime.drain());

        const QJsonObject queue = window.queueSnapshotObject(QStringLiteral("saved queue"));
        QVERIFY(!queue.contains(QStringLiteral("stopAfter")));
        const QJsonObject storedQueue = QJsonDocument::fromJson(
            window.m_state->setting(QStringLiteral("queue.state")).toUtf8()).object();
        QVERIFY(!storedQueue.contains(QStringLiteral("stopAfter")));
        const QJsonObject playback = QJsonDocument::fromJson(
            window.m_state->setting(QStringLiteral("playback.state")).toUtf8()).object();
        QVERIFY(!playback.contains(QStringLiteral("stopAfter")));
    }

    void cursorOnlySaveLeavesQueueStructureUntouched()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        const QVector<Track> tracks = syntheticQueueTracks(3);
        window.m_player->resetQueue(tracks, 0);
        QVERIFY(coreRuntime.drain());
        window.saveQueueState();
        QVERIFY(coreRuntime.drain());

        const QJsonObject structure = storedJsonObject(*window.m_state, QStringLiteral("queue.state"));
        QCOMPARE(structure.value(QStringLiteral("tracks")).toArray().size(), 3);
        QVERIFY(!structure.contains(QStringLiteral("index")));
        QVERIFY(!structure.contains(QStringLiteral("playNextInsertIndex")));
        const QString queueId = structure.value(QStringLiteral("queueId")).toString();
        QVERIFY(!queueId.isEmpty());
        QJsonObject cursor = storedJsonObject(*window.m_state, QStringLiteral("queue.cursor"));
        QCOMPARE(cursor.value(QStringLiteral("queueId")).toString(), queueId);
        QCOMPARE(cursor.value(QStringLiteral("index")).toInt(-1), 0);
        QCOMPARE(cursor.value(QStringLiteral("playNextInsertIndex")).toInt(-1), 1);

        // A sentinel in place of the stored structure exposes any rewrite of it,
        // which an identical re-serialization would otherwise hide.
        const QString sentinel = QStringLiteral("{\"sentinel\":true}");
        QVERIFY(window.m_state->setSetting(QStringLiteral("queue.state"), sentinel));
        window.m_player->resetQueue(tracks, 2, 3);
        QVERIFY(coreRuntime.drain());
        window.saveQueueState();
        QVERIFY(coreRuntime.drain());
        QCOMPARE(window.m_state->setting(QStringLiteral("queue.state")), sentinel);
        cursor = storedJsonObject(*window.m_state, QStringLiteral("queue.cursor"));
        QCOMPARE(cursor.value(QStringLiteral("queueId")).toString(), queueId);
        QCOMPARE(cursor.value(QStringLiteral("index")).toInt(-1), 2);
        QCOMPARE(cursor.value(QStringLiteral("playNextInsertIndex")).toInt(-1), 3);
    }

    void structuralQueueChangesRewriteQueueState()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        const QVector<Track> tracks = syntheticQueueTracks(3);
        window.m_player->resetQueue(tracks, 0);
        QVERIFY(coreRuntime.drain());
        window.saveQueueState();
        QVERIFY(coreRuntime.drain());
        const QString queueId = window.m_queueSnapshotStore->queueId();
        const QString sentinel = QStringLiteral("{\"sentinel\":true}");

        QVERIFY(window.m_state->setSetting(QStringLiteral("queue.state"), sentinel));
        window.m_player->appendTracks(syntheticQueueTracks(4).mid(3));
        QVERIFY(coreRuntime.drain());
        window.saveQueueState();
        QVERIFY(coreRuntime.drain());
        QJsonObject structure = storedJsonObject(*window.m_state, QStringLiteral("queue.state"));
        QCOMPARE(structure.value(QStringLiteral("tracks")).toArray().size(), 4);
        QCOMPARE(structure.value(QStringLiteral("queueId")).toString(), queueId);

        QVERIFY(window.m_state->setSetting(QStringLiteral("queue.state"), sentinel));
        window.m_player->updateTrackRating(tracks.at(1).path, 80, true);
        QVERIFY(coreRuntime.drain());
        window.saveQueueState();
        QVERIFY(coreRuntime.drain());
        structure = storedJsonObject(*window.m_state, QStringLiteral("queue.state"));
        const QJsonObject rated = structure.value(QStringLiteral("tracks")).toArray().at(1).toObject();
        QCOMPARE(rated.value(QStringLiteral("path")).toString(), tracks.at(1).path);
        QCOMPARE(rated.value(QStringLiteral("effectiveRating0To100")).toInt(-1), 80);
        QVERIFY(rated.value(QStringLiteral("hasUserRating")).toBool(false));

        QVERIFY(window.m_state->setSetting(QStringLiteral("queue.state"), sentinel));
        window.m_queueSnapshotStore->markQueueAsSpontaneous();
        QVERIFY(coreRuntime.drain());
        window.saveQueueState();
        QVERIFY(coreRuntime.drain());
        structure = storedJsonObject(*window.m_state, QStringLiteral("queue.state"));
        QCOMPARE(structure.value(QStringLiteral("tracks")).toArray().size(), 4);
        QVERIFY(structure.value(QStringLiteral("queueId")).toString() != queueId);
        QCOMPARE(storedJsonObject(*window.m_state, QStringLiteral("queue.cursor")).value(QStringLiteral("queueId")).toString(),
                 structure.value(QStringLiteral("queueId")).toString());
    }

    void restartRestoresQueueCursor()
    {
        const QVector<Track> tracks = syntheticQueueTracks(4);
        QString queueId;
        {
            NavigationFixture coreRuntime;
            QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
            [[maybe_unused]] AppCore &core = coreRuntime.core();
            auto windowOwner = coreRuntime.makeWindow();
            MainWindow &window = *windowOwner;
            window.m_player->resetQueue(tracks, 1, 3);
            QVERIFY(coreRuntime.drain());
            window.saveQueueState();
            QVERIFY(coreRuntime.drain());
            queueId = window.m_queueSnapshotStore->queueId();
            QVERIFY(!queueId.isEmpty());
        }
        {
            NavigationFixture coreRuntime;
            QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
            [[maybe_unused]] AppCore &core = coreRuntime.core();
            auto windowOwner = coreRuntime.makeWindow();
            MainWindow &window = *windowOwner;
            QCOMPARE(trackPaths(window.m_player->queue()), trackPaths(tracks));
            QCOMPARE(window.m_queueSnapshotStore->queueId(), queueId);
            QTRY_COMPARE(window.m_player->queueIndex(), 1);
            QTRY_COMPARE(window.m_player->playNextInsertIndex(), 3);
        }
        {
            // A cursor that belongs to another queue is ignored; the cursor
            // fields inside queue.state (as older documents carry them) win.
            {
                SettingsStore state(QDir(AppPaths::stateDir()).filePath(QStringLiteral("state.sqlite")));
                QJsonObject structure = storedJsonObject(state, QStringLiteral("queue.state"));
                structure.insert(QStringLiteral("index"), 2);
                structure.insert(QStringLiteral("playNextInsertIndex"), 4);
                QVERIFY(state.setSetting(QStringLiteral("queue.state"),
                                                    QString::fromUtf8(QJsonDocument(structure).toJson(QJsonDocument::Compact))));
                const QJsonObject foreignCursor{{QStringLiteral("queueId"), QStringLiteral("queue:other")},
                                                {QStringLiteral("index"), 0},
                                                {QStringLiteral("playNextInsertIndex"), 1}};
                QVERIFY(state.setSetting(QStringLiteral("queue.cursor"),
                                                    QString::fromUtf8(QJsonDocument(foreignCursor).toJson(QJsonDocument::Compact))));
                QVERIFY(RuntimeFixture::flushSettings(state));
            }
            NavigationFixture coreRuntime;
            QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
            [[maybe_unused]] AppCore &core = coreRuntime.core();
            auto windowOwner = coreRuntime.makeWindow();
            MainWindow &window = *windowOwner;
            QTRY_COMPARE(window.m_player->queueIndex(), 2);
            QTRY_COMPARE(window.m_player->playNextInsertIndex(), 4);
        }
        {
            {
                SettingsStore state(QDir(AppPaths::stateDir()).filePath(QStringLiteral("state.sqlite")));
                const QJsonObject staleCursor{{QStringLiteral("queueId"), queueId},
                                              {QStringLiteral("index"), 40},
                                              {QStringLiteral("playNextInsertIndex"), 41}};
                QVERIFY(state.setSetting(QStringLiteral("queue.cursor"),
                                                    QString::fromUtf8(QJsonDocument(staleCursor).toJson(QJsonDocument::Compact))));
                QVERIFY(RuntimeFixture::flushSettings(state));
            }
            NavigationFixture coreRuntime;
            QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
            [[maybe_unused]] AppCore &core = coreRuntime.core();
            auto windowOwner = coreRuntime.makeWindow();
            MainWindow &window = *windowOwner;
            QTRY_COMPARE(window.m_player->queueIndex(), 3);
            QTRY_COMPARE(window.m_player->playNextInsertIndex(), 4);
        }
    }

    void restoredRadioShuffleUsesCurrentTrackContext()
    {
        QTemporaryDir startupRoot;
        QVERIFY(startupRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", startupRoot.path().toUtf8());

        auto makeLibraryTrack = [&startupRoot](const QString &filename, const QString &title) {
            Track track;
            track.path = startupRoot.filePath(filename);
            track.parentDir = startupRoot.path();
            track.filename = filename;
            track.title = title;
            track.artistName = title + QStringLiteral(" Artist");
            track.albumArtistName = track.artistName;
            track.albumTitle = QStringLiteral("Test Album");
            track.durationMs = 180'000;
            track.fileSize = 44;
            track.fileMtime = 1;
            track.codec = QStringLiteral("wav");

            MetadataBlob::FullMetadata metadata;
            metadata.tags.insert(QStringLiteral("GENRE"), {QStringLiteral("Rock")});
            const MetadataBlob::Encoded encoded = MetadataBlob::encode(metadata);
            track.fullMetadataBlob = encoded.data;
            track.fullMetadataRawSize = encoded.rawSize;

            QFile file(track.path);
            if (file.open(QIODevice::WriteOnly)) {
                file.write(QByteArray::fromHex(
                    "524946462400000057415645666d7420100000000100010044ac000088580100020010006461746100000000"));
            }
            return track;
        };

        const Track current = makeLibraryTrack(QStringLiteral("current.wav"), QStringLiteral("Current"));
        const Track target = makeLibraryTrack(QStringLiteral("target.wav"), QStringLiteral("Target"));
        {
            NavigationFixture fixtureRuntime;
            QVERIFY2(fixtureRuntime.start(), qPrintable(fixtureRuntime.startupError()));
            AppCore &fixture = fixtureRuntime.core();
            QVERIFY2(fixture.database()->upsertTrack(current), qPrintable(fixture.database()->lastError()));
            QVERIFY2(fixture.database()->upsertTrack(target), qPrintable(fixture.database()->lastError()));
            fixture.player()->resetQueue({current}, 0, 1);
            fixture.queueSession()->saveQueueState();
            fixture.player()->setRadioShufflePercent(100);
            fixture.player()->setShuffleMode(ShuffleMode::Radio);
        }
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        QCOMPARE(core.player()->currentTrack().path, current.path);

        core.player()->next();

        QCOMPARE(core.player()->currentTrack().path, target.path);
        QVERIFY2(core.radioPickReason(target.path).contains(QStringLiteral("genre")),
                 qPrintable(core.radioPickReason(target.path)));
    }

    void radioAnchorModePersistsAndMenuActionsAreExclusive()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        core.database()->setSetting(QStringLiteral("radio.anchorMode"), QStringLiteral("invalid"));
        QCOMPARE(core.radioAnchorMode(), QStringLiteral("pinned"));
        core.setRadioAnchorMode(QStringLiteral("drift"));
        QCOMPARE(core.radioAnchorMode(), QStringLiteral("drift"));
        QCOMPARE(core.database()->setting(QStringLiteral("radio.anchorMode")), QStringLiteral("drift"));

        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        QMenu *radioMenu = nullptr;
        for (QAction *action : window.m_playerBar->m_menuBar->actions()) {
            if (action->text() == QStringLiteral("Radio")) {
                radioMenu = action->menu();
                break;
            }
        }
        QVERIFY(radioMenu != nullptr);
        QMenu *anchorMenu = nullptr;
        QAction *anchorAction = nullptr;
        QAction *explorationAction = nullptr;
        for (QAction *action : radioMenu->actions()) {
            if (action->text() == QStringLiteral("Anchor for new sessions")) {
                anchorAction = action;
                anchorMenu = action->menu();
            } else if (action->text() == QStringLiteral("Exploration…")) {
                explorationAction = action;
            }
        }
        QVERIFY(anchorAction != nullptr);
        QVERIFY(explorationAction != nullptr);
        QCOMPARE(radioMenu->actions().indexOf(anchorAction) + 1,
                 radioMenu->actions().indexOf(explorationAction));
        QVERIFY(anchorMenu != nullptr);
        QCOMPARE(anchorMenu->actions().size(), 2);
        QCOMPARE(anchorMenu->actions().at(0)->text(), QStringLiteral("Stay near the starting song"));
        QCOMPARE(anchorMenu->actions().at(1)->text(), QStringLiteral("Drift with what plays"));
        QVERIFY(anchorMenu->actions().at(0)->isCheckable());
        QVERIFY(anchorMenu->actions().at(1)->isCheckable());

        radioMenu->aboutToShow();
        QVERIFY(!anchorMenu->actions().at(0)->isChecked());
        QVERIFY(anchorMenu->actions().at(1)->isChecked());

        QSignalSpy modeSpy(window.m_playerBar, &PlayerBar::radioAnchorModeChanged);
        anchorMenu->actions().at(0)->trigger();
        QVERIFY(coreRuntime.drain());
        QVERIFY(anchorMenu->actions().at(0)->isChecked());
        QVERIFY(!anchorMenu->actions().at(1)->isChecked());
        QCOMPARE(core.radioAnchorMode(), QStringLiteral("pinned"));
        QCOMPARE(modeSpy.count(), 1);
    }

    void radioSelectionFiltersMissingTracksBeforeSnapshot()
    {
        QTemporaryDir libraryRoot;
        QVERIFY(libraryRoot.isValid());
        const QString libraryPath = libraryRoot.filePath(QStringLiteral("library-track.wav"));
        const QString missingPath = libraryRoot.filePath(QStringLiteral("missing-track.wav"));
        QVERIFY(writeSilentWav(libraryPath));

        Track libraryTrack;
        libraryTrack.path = libraryPath;
        libraryTrack.parentDir = libraryRoot.path();
        libraryTrack.filename = QStringLiteral("library-track.wav");
        libraryTrack.title = QStringLiteral("Library track");
        libraryTrack.artistName = QStringLiteral("Library artist");
        libraryTrack.albumArtistName = libraryTrack.artistName;
        libraryTrack.albumTitle = QStringLiteral("Library album");
        libraryTrack.codec = QStringLiteral("wav");
        MetadataBlob::FullMetadata metadata;
        metadata.tags.insert(QStringLiteral("GENRE"), {QStringLiteral("Rock")});
        const MetadataBlob::Encoded encoded = MetadataBlob::encode(metadata);
        libraryTrack.fullMetadataBlob = encoded.data;
        libraryTrack.fullMetadataRawSize = encoded.rawSize;

        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        QVERIFY2(core.database()->upsertTrack(libraryTrack), qPrintable(core.database()->lastError()));
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        Track sentinel;
        sentinel.path = QStringLiteral("/sentinel.wav");
        Track sentinelTwo;
        sentinelTwo.path = QStringLiteral("/sentinel-2.wav");
        window.m_player->resetQueue({sentinel, sentinelTwo}, 0);
        QVERIFY(coreRuntime.drain());
        window.startRadioFromSeeds({missingPath, libraryPath, libraryPath});
        QVERIFY(coreRuntime.drain());

        QTRY_COMPARE(window.m_player->queue().first().path, libraryPath);
        QVERIFY(core.player()->radioActive());
        const QJsonArray radioBacklog = window.loadQueueSnapshotsRoot()
            .value(QStringLiteral("radioBacklog")).toArray();
        QCOMPARE(radioBacklog.size(), 1);
        QCOMPARE(radioBacklog.first().toObject().value(QStringLiteral("tracks")).toArray()
                     .first().toObject().value(QStringLiteral("path")).toString(), sentinel.path);

        core.stopRadio();
        window.m_player->resetQueue({sentinel, sentinelTwo}, 0);
        QVERIFY(coreRuntime.drain());
        const int backlogBeforeMissing = window.loadQueueSnapshotsRoot()
            .value(QStringLiteral("radioBacklog")).toArray().size();
        window.startRadioFromSeeds({missingPath, libraryRoot.filePath(QStringLiteral("also-missing.wav"))});
        QVERIFY(coreRuntime.drain());
        QTRY_COMPARE(window.statusBar()->currentMessage(),
                 QStringLiteral("Start Radio: none of these tracks are in the library"));
        window.startRadioFromSeeds({missingPath});
        QVERIFY(coreRuntime.drain());
        QTRY_COMPARE(window.statusBar()->currentMessage(),
                 QStringLiteral("Start Radio: that track is not in the library"));
        QTRY_COMPARE(window.m_player->queue().first().path, sentinel.path);
        QVERIFY(!core.player()->radioActive());
        QCOMPARE(window.loadQueueSnapshotsRoot().value(QStringLiteral("radioBacklog")).toArray().size(),
                 backlogBeforeMissing);
    }

    void fileExplorerRadioKeepsResolvableMixedSelection()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        NavigationFixture coreRuntime([] { return new RuntimeTest::InertPlayback; });
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        Track unresolved;
        unresolved.path = directory.filePath(QStringLiteral("a-unresolved.wav"));
        unresolved.filename = QStringLiteral("a-unresolved.wav");
        Track libraryTrack;
        libraryTrack.path = directory.filePath(QStringLiteral("b-library.wav"));
        libraryTrack.filename = QStringLiteral("b-library.wav");
        libraryTrack.parentDir = directory.path();
        libraryTrack.title = QStringLiteral("Library track");
        libraryTrack.artistName = libraryTrack.albumArtistName = QStringLiteral("Fixture artist");
        libraryTrack.albumTitle = QStringLiteral("Fixture album");

        QVERIFY(writeSilentWav(unresolved.path));
        QVERIFY(writeSilentWav(libraryTrack.path));
        QVERIFY2(coreRuntime.core().database()->upsertTrack(libraryTrack),
                 qPrintable(coreRuntime.core().database()->lastError()));
        FileExplorerView view;
        view.setLibraryReader(coreRuntime.reader());
        view.setMode(FileExplorerMode::FreeRoam);
        view.setRootPath(directory.path());
        view.resize(640, 260);
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        auto *tree = view.findChild<QTreeWidget *>();
        QVERIFY(tree != nullptr);
        QTRY_COMPARE(tree->topLevelItemCount(), 2);
        tree->selectAll();

        QSignalSpy startSpy(&view, &FileExplorerView::startRadioRequested);
        bool sawStartRadio = false;
        QTimer::singleShot(0, [&]() {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (menu == nullptr) {
                return;
            }
            for (QAction *action : menu->actions()) {
                if (action->text() == QStringLiteral("Start Radio (2)")) {
                    sawStartRadio = true;
                    action->trigger();
                    break;
                }
            }
            menu->close();
        });

        const QRect rowRect = tree->visualRect(tree->model()->index(0, 0));
        QVERIFY(QMetaObject::invokeMethod(tree, "customContextMenuRequested",
                                          Qt::DirectConnection,
                                          Q_ARG(QPoint, rowRect.center())));
        QVERIFY(sawStartRadio);
        QCOMPARE(startSpy.count(), 1);
        const QVector<Track> tracks = qvariant_cast<QVector<Track>>(startSpy.first().at(0));
        QCOMPARE(tracks.size(), 1);
        QCOMPARE(tracks.first().path, libraryTrack.path);
    }

    void radioQueueLifecycleReconcilesPendingPaths()
    {
        const auto candidate = [](const QString &path, const QString &artist) {
            TrackScorer::Candidate row;
            row.path = path;
            row.songKey = QStringLiteral("song:") + path;
            row.artistFolded = artist;
            row.albumKey = QStringLiteral("album:") + path;
            row.genresFolded = {QStringLiteral("rock")};
            return row;
        };

        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        const QString anchorPath = QStringLiteral("/anchor.wav");
        const QVector<TrackScorer::Candidate> pool{
            candidate(QStringLiteral("/pick-a.wav"), QStringLiteral("artist-a")),
            candidate(QStringLiteral("/pick-b.wav"), QStringLiteral("artist-b")),
            candidate(QStringLiteral("/pick-c.wav"), QStringLiteral("artist-c")),
        };
        const QVector<TrackScorer::Candidate> anchors{
            candidate(anchorPath, QStringLiteral("anchor")),
        };
        auto session = std::make_unique<RadioSession>(
            pool, QHash<QString, TrackScorer::Affinity>{}, QHash<QString, double>{}, anchors,
            RadioSession::ContextMode::MovingContext, 30, 1'000'000'000);
        const QVector<Track> picks = session->nextTracks(3, {}, [](const QString &path) {
            Track track;
            track.path = path;
            return track;
        });
        QCOMPARE(picks.size(), 3);

        QVector<Track> queue{Track{.path = anchorPath}};
        queue += picks;
        Track manual;
        manual.path = QStringLiteral("/manual.wav");
        queue.insert(3, manual);
        core.player()->resetQueue(queue, 0);
        core.m_radioSession = std::move(session);
        const QStringList generatedPaths = trackPaths(picks);
        core.m_radioPickPaths = QSet<QString>(generatedPaths.cbegin(), generatedPaths.cend());
        core.m_radioSessionKind = QStringLiteral("seeded");
        core.m_radioSessionSeedPaths = {anchorPath};
        core.m_radioSessionSeedPath = anchorPath;
        core.m_radioSessionAnchorMode = QStringLiteral("drift");
        core.player()->setRadioActive(true);
        core.reconcileRadioPendingState();

        auto pendingPaths = [&core]() {
            QStringList paths;
            for (const QJsonValue &value : core.m_radioSession->constraintState()
                                                .value(QStringLiteral("pendingPaths")).toArray()) {
                paths.push_back(value.toString());
            }
            return paths;
        };
        const auto orderedGeneratedPaths = [&core]() {
            QStringList paths;
            const int firstPendingRow = std::max(0, core.player()->queueIndex() + 1);
            for (int row = firstPendingRow; row < core.player()->queue().size(); ++row) {
                const QString &path = core.player()->queue().at(row).path;
                if (core.m_radioPickPaths.contains(path)) {
                    paths.push_back(path);
                }
            }
            return paths;
        };
        QCOMPARE(pendingPaths(), orderedGeneratedPaths());

        core.player()->removeRows({2});
        QCOMPARE(pendingPaths(), orderedGeneratedPaths());

        core.player()->moveRows({3}, 1);
        QCOMPARE(pendingPaths(), orderedGeneratedPaths());

        core.player()->resetQueue({queue.at(0), picks.at(2), manual}, 0);
        QCOMPARE(pendingPaths(), orderedGeneratedPaths());
        const QJsonObject saved = QJsonDocument::fromJson(
            core.settings()->setting(QStringLiteral("radio.session.state")).toUtf8()).object();
        QJsonArray expectedPending;
        for (const QString &path : orderedGeneratedPaths()) {
            expectedPending.append(path);
        }
        QCOMPARE(saved.value(QStringLiteral("pendingPaths")).toArray(), expectedPending);
        core.stopRadio();
    }

    void radioRefreshPicksBelowReconcilesPendingState()
    {
        QTemporaryDir libraryRoot;
        QVERIFY(libraryRoot.isValid());
        const auto candidate = [](const QString &path, int index) {
            TrackScorer::Candidate row;
            row.path = path;
            row.songKey = QStringLiteral("song:refresh-") + QString::number(index);
            row.artistFolded = QStringLiteral("refresh-artist-") + QString::number(index);
            row.albumKey = QStringLiteral("album:refresh-") + QString::number(index);
            row.genresFolded = {QStringLiteral("rock")};
            return row;
        };

        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        core.player()->setPathResolver([](const Track &track) { return track.path; });
        QVector<TrackScorer::Candidate> pool;
        pool.reserve(5);
        for (int index = 0; index < 5; ++index) {
            const QString filename = QStringLiteral("refresh-%1.wav").arg(index);
            Track track;
            track.path = libraryRoot.filePath(filename);
            track.parentDir = libraryRoot.path();
            track.filename = filename;
            track.title = filename;
            track.artistName = QStringLiteral("Refresh artist %1").arg(index);
            track.albumArtistName = track.artistName;
            track.albumTitle = QStringLiteral("Refresh album %1").arg(index);
            track.fileSize = 1;
            track.fileMtime = 1;
            track.codec = QStringLiteral("wav");
            QVERIFY(writeSilentWav(track.path));
            QVERIFY2(core.database()->upsertTrack(track), qPrintable(core.database()->lastError()));
            pool.push_back(candidate(track.path, index));
        }

        const QString anchorPath = QStringLiteral("/refresh-anchor.wav");
        const QVector<TrackScorer::Candidate> anchors{
            candidate(anchorPath, 99),
        };
        auto session = std::make_unique<RadioSession>(
            pool, QHash<QString, TrackScorer::Affinity>{}, QHash<QString, double>{}, anchors,
            RadioSession::ContextMode::MovingContext, 30, 1'000'000'000);
        const QVector<Track> picks = session->nextTracks(3, {}, [](const QString &path) {
            Track track;
            track.path = path;
            return track;
        });
        QCOMPARE(picks.size(), 3);

        Track anchor;
        anchor.path = anchorPath;
        Track manual;
        manual.path = QStringLiteral("/refresh-manual.wav");
        core.player()->resetQueue({anchor, picks.at(0), picks.at(1), manual, picks.at(2)}, 0);
        core.m_radioSession = std::move(session);
        const QStringList generatedPaths = trackPaths(picks);
        core.m_radioPickPaths = QSet<QString>(generatedPaths.cbegin(), generatedPaths.cend());
        core.m_radioSessionKind = QStringLiteral("seeded");
        core.m_radioSessionSeedPaths = {anchorPath};
        core.m_radioSessionSeedPath = anchorPath;
        core.m_radioSessionAnchorMode = QStringLiteral("drift");
        core.setRadioBatchSize(1);
        core.player()->setRadioActive(true);
        core.reconcileRadioPendingState();

        const QString keptPath = picks.at(0).path;
        const QString refreshedPath = picks.at(1).path;
        const QString laterRefreshedPath = picks.at(2).path;
        QVERIFY(core.refreshRadioPicksBelow(1));
        QVERIFY(core.m_radioTopUpInProgress);
        QTRY_VERIFY_WITH_TIMEOUT(!core.m_radioTopUpInProgress, 10000);

        QStringList pendingPaths;
        for (const QJsonValue &value : core.m_radioSession->constraintState()
                                             .value(QStringLiteral("pendingPaths")).toArray()) {
            pendingPaths.push_back(value.toString());
        }
        QVERIFY(pendingPaths.contains(keptPath));
        QVERIFY(!pendingPaths.contains(refreshedPath));
        QVERIFY(!pendingPaths.contains(laterRefreshedPath));

        QStringList queuePaths;
        for (const Track &track : core.player()->queue()) {
            queuePaths.push_back(track.path);
        }
        QVERIFY(queuePaths.contains(keptPath));
        QVERIFY(queuePaths.contains(manual.path));
        QVERIFY(!queuePaths.contains(refreshedPath));
        QVERIFY(!queuePaths.contains(laterRefreshedPath));
        core.stopRadio();
    }

    void radioForwardJumpReconcilesPendingAndConfirmsCurrent()
    {
        const auto candidate = [](const QString &path, const QString &artist) {
            TrackScorer::Candidate row;
            row.path = path;
            row.songKey = QStringLiteral("song:") + path;
            row.artistFolded = artist;
            row.albumKey = QStringLiteral("album:") + path;
            row.genresFolded = {QStringLiteral("rock")};
            return row;
        };

        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        core.player()->setPathResolver([](const Track &track) { return track.path; });
        const QString anchorPath = QStringLiteral("/forward-anchor.wav");
        const QVector<TrackScorer::Candidate> pool{
            candidate(QStringLiteral("/forward-a.wav"), QStringLiteral("artist-a")),
            candidate(QStringLiteral("/forward-b.wav"), QStringLiteral("artist-b")),
            candidate(QStringLiteral("/forward-c.wav"), QStringLiteral("artist-c")),
        };
        const QVector<TrackScorer::Candidate> anchors{candidate(anchorPath, QStringLiteral("anchor"))};
        auto session = std::make_unique<RadioSession>(
            pool, QHash<QString, TrackScorer::Affinity>{}, QHash<QString, double>{}, anchors,
            RadioSession::ContextMode::MovingContext, 30, 1'000'000'000);
        const QVector<Track> picks = session->nextTracks(3, {}, [](const QString &path) {
            Track track;
            track.path = path;
            return track;
        });
        QCOMPARE(picks.size(), 3);
        Track anchor;
        anchor.path = anchorPath;
        Track manual;
        manual.path = QStringLiteral("/forward-manual.wav");
        QVector<Track> queue{anchor, picks.at(0), picks.at(1), manual, picks.at(2)};
        core.player()->resetQueue(queue, 0);
        core.m_radioSession = std::move(session);
        const QStringList generatedPaths = trackPaths(picks);
        core.m_radioPickPaths = QSet<QString>(generatedPaths.cbegin(), generatedPaths.cend());
        core.m_radioSessionKind = QStringLiteral("seeded");
        core.m_radioSessionSeedPaths = {anchorPath};
        core.m_radioSessionSeedPath = anchorPath;
        core.m_radioSessionAnchorMode = QStringLiteral("drift");
        core.player()->setRadioActive(true);
        core.reconcileRadioPendingState();

        core.player()->playAt(2, true, true, true);
        const QJsonObject state = core.m_radioSession->constraintState();
        QCOMPARE(state.value(QStringLiteral("pendingPaths")).toArray(), QJsonArray{picks.at(2).path});
        const QJsonArray confirmed = state.value(QStringLiteral("confirmedContext")).toArray();
        QCOMPARE(confirmed.size(), 1);
        QCOMPARE(confirmed.first().toObject().value(QStringLiteral("path")).toString(), picks.at(1).path);
        const QJsonObject saved = QJsonDocument::fromJson(
            core.settings()->setting(QStringLiteral("radio.session.state")).toUtf8()).object();
        QCOMPARE(saved.value(QStringLiteral("pendingPaths")).toArray(), QJsonArray{picks.at(2).path});
        core.stopRadio();
    }

    void radioQueueRevisionRejectsStaleWorkerCompletion()
    {
        QTemporaryDir libraryRoot;
        QVERIFY(libraryRoot.isValid());
        const QString generatedPath = libraryRoot.filePath(QStringLiteral("stale-worker.wav"));
        QVERIFY(writeSilentWav(generatedPath));

        Track generatedTrack;
        generatedTrack.path = generatedPath;
        generatedTrack.parentDir = libraryRoot.path();
        generatedTrack.filename = QStringLiteral("stale-worker.wav");
        generatedTrack.title = QStringLiteral("Stale worker");
        generatedTrack.artistName = QStringLiteral("Stale artist");
        generatedTrack.albumArtistName = generatedTrack.artistName;
        generatedTrack.albumTitle = QStringLiteral("Stale album");
        generatedTrack.fileSize = 1;
        generatedTrack.fileMtime = 1;
        generatedTrack.codec = QStringLiteral("wav");

        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        QVERIFY2(core.database()->upsertTrack(generatedTrack), qPrintable(core.database()->lastError()));
        core.player()->setPathResolver([](const Track &track) { return track.path; });
        TrackScorer::Candidate generated;
        generated.path = generatedPath;
        generated.songKey = QStringLiteral("song:stale-worker");
        generated.artistFolded = QStringLiteral("stale-artist");
        generated.albumKey = QStringLiteral("album:stale-worker");
        generated.genresFolded = {QStringLiteral("rock")};
        auto session = std::make_unique<RadioSession>(
            QVector<TrackScorer::Candidate>{generated}, QHash<QString, TrackScorer::Affinity>{},
            QHash<QString, double>{}, QVector<TrackScorer::Candidate>{},
            RadioSession::ContextMode::MovingContext, 30, 1'000'000'000);
        Track current;
        current.path = QStringLiteral("/stale-current.wav");
        Track manual;
        manual.path = QStringLiteral("/stale-manual.wav");
        core.player()->resetQueue({current}, 0);
        core.m_radioSession = std::move(session);
        core.m_radioSessionKind = QStringLiteral("seeded");
        core.m_radioSessionSeedPath = current.path;
        core.m_radioSessionSeedPaths = {current.path};
        core.m_radioSessionAnchorMode = QStringLiteral("drift");
        core.setRadioBatchSize(1);
        core.player()->setRadioActive(true);
        core.reconcileRadioPendingState();

        const QJsonObject before = core.m_radioSession->constraintState();
        QSignalSpy loading(&core, &AppCore::radioLoadingChanged);
        core.appendRadioBatch(1);
        QVERIFY(core.m_radioTopUpInProgress);
        const quint64 capturedWorkerRevision = core.m_radioQueueRevision;
        core.player()->appendTracks({manual});
        QVERIFY(core.m_radioQueueRevision > capturedWorkerRevision);
        QVERIFY(capturedWorkerRevision != core.m_radioQueueRevision);
        QTRY_VERIFY_WITH_TIMEOUT(!core.m_radioTopUpInProgress
                                     && !loading.isEmpty()
                                     && !loading.last().at(0).toBool(),
                                 10000);

        QStringList queuePaths;
        for (const Track &track : core.player()->queue()) {
            queuePaths.push_back(track.path);
        }
        QVERIFY(!queuePaths.contains(generatedPath));
        QVERIFY(!core.m_radioPickPaths.contains(generatedPath));
        const QJsonObject after = core.m_radioSession->constraintState();
        QCOMPARE(after.value(QStringLiteral("pendingPaths")), before.value(QStringLiteral("pendingPaths")));
        QCOMPARE(after.value(QStringLiteral("usedPaths")), before.value(QStringLiteral("usedPaths")));
        QCOMPARE(after.value(QStringLiteral("generatedPickCount")),
                 before.value(QStringLiteral("generatedPickCount")));
        QVERIFY(core.m_radioSession->reasonComponentsFor(generatedPath).isEmpty());
        QVERIFY(core.m_radioSession->pickReasons().isEmpty());
        core.stopRadio();
    }

    void radioPreparedJitPickLeavesInFlightBatchValid()
    {
        // Caller-visible claim: a just-in-time pick prepared while a batch is
        // in flight is only a proposal. It marks no radio pick and leaves the
        // session as the batch saw it, so the batch's pick is queued. Rejects
        // a prepared pick that consumes constraint state and so discards the
        // batch scored before it.
        QTemporaryDir libraryRoot;
        QVERIFY(libraryRoot.isValid());
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();

        QVector<TrackScorer::Candidate> candidates;
        for (int index = 0; index < 2; ++index) {
            Track track;
            track.path = libraryRoot.filePath(QStringLiteral("jit-race-%1.wav").arg(index));
            track.parentDir = libraryRoot.path();
            track.filename = QFileInfo(track.path).fileName();
            track.title = QStringLiteral("JIT race %1").arg(index);
            track.artistName = QStringLiteral("JIT artist %1").arg(index);
            track.albumArtistName = track.artistName;
            track.albumTitle = QStringLiteral("JIT album %1").arg(index);
            track.fileSize = 1;
            track.fileMtime = 1;
            track.codec = QStringLiteral("wav");
            QVERIFY(writeSilentWav(track.path));
            QVERIFY2(core.database()->upsertTrack(track), qPrintable(core.database()->lastError()));

            TrackScorer::Candidate candidate;
            candidate.path = track.path;
            candidate.songKey = QStringLiteral("song:jit-race-%1").arg(index);
            candidate.artistFolded = QStringLiteral("jit-artist-%1").arg(index);
            candidate.albumKey = QStringLiteral("album:jit-race-%1").arg(index);
            candidate.genresFolded = {QStringLiteral("rock")};
            candidates.push_back(std::move(candidate));
        }

        Track current;
        current.path = QStringLiteral("/jit-current.wav");
        core.player()->resetQueue({current}, 0);
        core.m_radioSession = std::make_unique<RadioSession>(
            candidates, QHash<QString, TrackScorer::Affinity>{}, QHash<QString, double>{},
            QVector<TrackScorer::Candidate>{}, RadioSession::ContextMode::MovingContext,
            30, 1'000'000'000);
        core.m_radioSessionKind = QStringLiteral("seeded");
        core.m_radioSessionSeedPath = current.path;
        core.m_radioSessionSeedPaths = {current.path};
        core.m_radioSessionAnchorMode = QStringLiteral("drift");
        core.setRadioBatchSize(1);
        core.player()->setRadioActive(true);
        core.installRadioProvider(/*markPicksAsRadio=*/true);

        core.appendRadioBatch(1);
        QVERIFY(core.m_radioTopUpInProgress);
        core.player()->setRepeatMode(RepeatMode::All);
        QVERIFY(core.m_radioPickPaths.isEmpty());

        QTRY_VERIFY_WITH_TIMEOUT(!core.m_radioTopUpInProgress, 10000);
        QCOMPARE(core.player()->queue().size(), 2);
        const QString batchPick = core.player()->queue().last().path;
        QCOMPARE(core.m_radioPickPaths, QSet<QString>{batchPick});
        const QJsonArray usedPaths = core.m_radioSession->constraintState()
                                         .value(QStringLiteral("usedPaths")).toArray();
        QCOMPARE(usedPaths, QJsonArray{batchPick});
        core.stopRadio();
    }

    void radioBatchDropsGuiResolutionFailure()
    {
        QTemporaryDir libraryRoot;
        QVERIFY(libraryRoot.isValid());
        const QString generatedPath = libraryRoot.filePath(QStringLiteral("gui-resolution.wav"));
        QVERIFY(writeSilentWav(generatedPath));

        Track generatedTrack;
        generatedTrack.path = generatedPath;
        generatedTrack.parentDir = libraryRoot.path();
        generatedTrack.filename = QStringLiteral("gui-resolution.wav");
        generatedTrack.title = QStringLiteral("GUI resolution");
        generatedTrack.artistName = QStringLiteral("GUI artist");
        generatedTrack.albumArtistName = generatedTrack.artistName;
        generatedTrack.albumTitle = QStringLiteral("GUI album");
        generatedTrack.fileSize = 1;
        generatedTrack.fileMtime = 1;
        generatedTrack.codec = QStringLiteral("wav");

        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        QVERIFY2(core.database()->upsertTrack(generatedTrack), qPrintable(core.database()->lastError()));
        TrackScorer::Candidate generated;
        generated.path = generatedPath;
        generated.songKey = QStringLiteral("song:gui-resolution");
        generated.artistFolded = QStringLiteral("gui-artist");
        generated.albumKey = QStringLiteral("album:gui-resolution");
        generated.genresFolded = {QStringLiteral("rock")};
        auto session = std::make_unique<RadioSession>(
            QVector<TrackScorer::Candidate>{generated}, QHash<QString, TrackScorer::Affinity>{},
            QHash<QString, double>{}, QVector<TrackScorer::Candidate>{},
            RadioSession::ContextMode::MovingContext, 30, 1'000'000'000);
        Track current;
        current.path = QStringLiteral("/gui-resolution-current.wav");
        core.player()->resetQueue({current}, 0);
        core.m_radioSession = std::move(session);
        core.m_radioSessionKind = QStringLiteral("seeded");
        core.m_radioSessionSeedPath = current.path;
        core.m_radioSessionSeedPaths = {current.path};
        core.m_radioSessionAnchorMode = QStringLiteral("drift");
        core.setRadioBatchSize(1);
        core.player()->setRadioActive(true);
        core.reconcileRadioPendingState();

        core.appendRadioBatch(1);
        QVERIFY(core.m_radioTopUpInProgress);
        QCOMPARE(core.database()->markTracksMissing({generatedPath}), 1);
        QCOMPARE(core.database()->removeMissingTracks(), 1);
        QTRY_VERIFY_WITH_TIMEOUT(!core.m_radioTopUpInProgress, 10000);

        QStringList queuePaths;
        for (const Track &track : core.player()->queue()) {
            queuePaths.push_back(track.path);
        }
        QVERIFY(!queuePaths.contains(generatedPath));
        QVERIFY(!core.m_radioPickPaths.contains(generatedPath));
        const QJsonObject state = core.m_radioSession->constraintState();
        QCOMPARE(state.value(QStringLiteral("pendingPaths")).toArray(), QJsonArray{});
        core.stopRadio();
    }

    void persistedRadioStateNamesThePicksTheBatchJustReturned()
    {
        // The saved document carries the set of paths radio itself chose, and a
        // restart recognizes its own picks by nothing else. A save taken before
        // the batch's picks are marked would name the set as it stood one batch
        // ago, and the newest picks would come back as if the user had queued
        // them.
        QTemporaryDir libraryRoot;
        QVERIFY(libraryRoot.isValid());
        const auto makeTrack = [&libraryRoot](const QString &filename, const QString &artist) {
            Track track;
            track.path = libraryRoot.filePath(filename);
            track.parentDir = libraryRoot.path();
            track.filename = filename;
            track.title = filename;
            track.artistName = artist;
            track.albumArtistName = artist;
            track.albumTitle = QStringLiteral("Radio album");
            track.durationMs = 180'000;
            track.fileSize = 44;
            track.fileMtime = 1;
            track.codec = QStringLiteral("wav");
            return track;
        };
        const Track current = makeTrack(QStringLiteral("current.wav"), QStringLiteral("Current"));
        const Track candidateTrack = makeTrack(QStringLiteral("candidate.wav"), QStringLiteral("Candidate"));
        QVERIFY(writeSilentWav(current.path));
        QVERIFY(writeSilentWav(candidateTrack.path));

        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        for (const Track &track : {current, candidateTrack}) {
            QVERIFY2(core.database()->upsertTrack(track), qPrintable(core.database()->lastError()));
        }
        core.player()->resetQueue({current}, 0);

        TrackScorer::Candidate candidate;
        candidate.path = candidateTrack.path;
        candidate.songKey = QStringLiteral("song:candidate");
        candidate.artistFolded = QStringLiteral("candidate");
        candidate.albumKey = QStringLiteral("candidate-album");
        core.m_radioSession = std::make_unique<RadioSession>(
            QVector<TrackScorer::Candidate>{candidate}, QHash<QString, TrackScorer::Affinity>{},
            QHash<QString, double>{}, 30, QDateTime::currentSecsSinceEpoch());
        core.m_radioSessionKind = QStringLiteral("seeded");
        core.m_radioSessionSeedPath = current.path;
        core.m_radioSessionSeedPaths = {current.path};
        core.player()->setRadioActive(true);
        core.installRadioProvider(/*markPicksAsRadio=*/true);

        // Capture the persisted state right after the provider commits the pick
        // and before currentTrackChanged runs any follow-up save.
        QString savedAtCommit;
        const auto inspectAtInject = connect(core.player(), &PlayerCore::aboutToInjectLibraryTrack, this,
            [&core, &savedAtCommit](const Track &) {
                savedAtCommit = core.settings()->setting(QStringLiteral("radio.session.state"));
            });

        core.player()->next();
        disconnect(inspectAtInject);
        QTRY_VERIFY_WITH_TIMEOUT(core.player()->queue().size() == 2, 10000);
        QCOMPARE(core.player()->queue().last().path, candidateTrack.path);
        QVERIFY(!savedAtCommit.isEmpty());

        const QJsonObject saved = QJsonDocument::fromJson(savedAtCommit.toUtf8()).object();
        QStringList persistedPicks;
        for (const QJsonValue &value : saved.value(QStringLiteral("radioPickPaths")).toArray()) {
            persistedPicks.push_back(value.toString());
        }
        QVERIFY2(persistedPicks.contains(candidateTrack.path),
                 qPrintable(QStringLiteral("saved pick set was %1").arg(persistedPicks.join(QLatin1Char(',')))));
        core.stopRadio();
        core.player()->stop();
    }

    void radioPickRestoreUsesExplicitIdentity()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        Track anchor;
        anchor.path = QStringLiteral("/restore-anchor.wav");
        anchor.artistName = QStringLiteral("Anchor");
        anchor.parentDir = QStringLiteral("/");
        anchor.filename = QStringLiteral("restore-anchor.wav");
        anchor.fileSize = 1;
        anchor.fileMtime = 1;
        anchor.albumArtistName = anchor.artistName;
        anchor.albumTitle = QStringLiteral("Anchor album");
        anchor.title = QStringLiteral("Anchor");
        MetadataBlob::FullMetadata anchorMetadata;
        anchorMetadata.tags.insert(QStringLiteral("GENRE"), {QStringLiteral("Rock")});
        anchor.fullMetadataBlob = MetadataBlob::encode(anchorMetadata).data;
        Track manual = anchor;
        manual.path = QStringLiteral("/manual-interruption.wav");
        manual.artistName = QStringLiteral("Manual");
        manual.albumArtistName = manual.artistName;
        manual.title = QStringLiteral("Manual");
        Track pick = anchor;
        pick.path = QStringLiteral("/generated-pick.wav");
        pick.artistName = QStringLiteral("Generated");
        pick.albumArtistName = pick.artistName;
        pick.title = QStringLiteral("Generated");
        for (const Track &track : {anchor, manual, pick}) {
            QVERIFY2(core.database()->upsertTrack(track), qPrintable(core.database()->lastError()));
        }
        core.player()->resetQueue({anchor, manual, pick}, 0);

        const auto stateWith = [](bool explicitIdentity, bool pendingIdentity) {
            QJsonObject state{
                {QStringLiteral("active"), true},
                {QStringLiteral("kind"), QStringLiteral("seeded")},
                {QStringLiteral("seedPath"), QStringLiteral("/restore-anchor.wav")},
                {QStringLiteral("seedPaths"), QJsonArray{QStringLiteral("/restore-anchor.wav")}},
                {QStringLiteral("anchorMode"), QStringLiteral("drift")},
                {QStringLiteral("exploration"), 30},
                {QStringLiteral("usedPaths"), QJsonArray{
                    QStringLiteral("/manual-interruption.wav"), QStringLiteral("/generated-pick.wav")}},
            };
            if (explicitIdentity) {
                state.insert(QStringLiteral("radioPickPaths"), QJsonArray{
                    QStringLiteral("/restore-anchor.wav"), QStringLiteral("/generated-pick.wav")});
            }
            if (pendingIdentity) {
                state.insert(QStringLiteral("pendingPaths"), QJsonArray{
                    explicitIdentity ? QStringLiteral("/manual-interruption.wav")
                                     : QStringLiteral("/generated-pick.wav")});
            }
            return state;
        };
        const auto restore = [&core, &anchor, &manual, &pick](const QJsonObject &state,
                                                                 const QSet<QString> &expectedPaths) {
            core.stopRadio();
            core.player()->setRadioActive(false);
            core.player()->resetQueue({anchor, manual, pick}, 0);
            core.settings()->setSetting(QStringLiteral("radio.session.state"),
                                        QString::fromUtf8(QJsonDocument(state).toJson(QJsonDocument::Compact)));
            core.m_radioRestoreDone = false;
            core.maybeRestoreRadioSession();
            QTRY_VERIFY_WITH_TIMEOUT(core.player()->radioActive(), 10000);
            QCOMPARE(core.m_radioPickPaths, expectedPaths);
        };

        restore(stateWith(true, true), QSet<QString>{pick.path});
        restore(stateWith(false, true), QSet<QString>{pick.path});
        restore(stateWith(false, false), QSet<QString>{manual.path, pick.path});
        core.stopRadio();
    }

    void movingMultiAnchorStartPersistsAndRestoresOrderedState()
    {
        QTemporaryDir libraryRoot;
        QVERIFY(libraryRoot.isValid());
        auto makeLibraryTrack = [&libraryRoot](const QString &filename, const QString &artist,
                                                const QString &genre) {
            Track track;
            track.path = libraryRoot.filePath(filename);
            track.parentDir = libraryRoot.path();
            track.filename = filename;
            track.title = filename;
            track.artistName = artist;
            track.albumArtistName = artist;
            track.albumTitle = QStringLiteral("Radio album");
            track.durationMs = 180'000;
            track.fileSize = 44;
            track.fileMtime = 1;
            track.codec = QStringLiteral("wav");
            MetadataBlob::FullMetadata metadata;
            metadata.tags.insert(QStringLiteral("GENRE"), {genre});
            const MetadataBlob::Encoded encoded = MetadataBlob::encode(metadata);
            track.fullMetadataBlob = encoded.data;
            track.fullMetadataRawSize = encoded.rawSize;
            return track;
        };

        const Track first = makeLibraryTrack(QStringLiteral("first.wav"), QStringLiteral("First Artist"),
                                             QStringLiteral("Rock"));
        const Track second = makeLibraryTrack(QStringLiteral("second.wav"), QStringLiteral("Second Artist"),
                                              QStringLiteral("Jazz"));
        const Track rockCandidate = makeLibraryTrack(QStringLiteral("candidate-rock.wav"),
                                                     QStringLiteral("Rock Candidate"), QStringLiteral("Rock"));
        const Track jazzCandidate = makeLibraryTrack(QStringLiteral("candidate-jazz.wav"),
                                                     QStringLiteral("Jazz Candidate"), QStringLiteral("Jazz"));
        QVERIFY(writeSilentWav(first.path));
        QVERIFY(writeSilentWav(second.path));
        QVERIFY(writeSilentWav(rockCandidate.path));
        QVERIFY(writeSilentWav(jazzCandidate.path));
        const QString missing = libraryRoot.filePath(QStringLiteral("missing.wav"));

        {
            NavigationFixture coreRuntime;
            QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
            [[maybe_unused]] AppCore &core = coreRuntime.core();
            QVERIFY2(core.database()->upsertTrack(first), qPrintable(core.database()->lastError()));
            QVERIFY2(core.database()->upsertTrack(second), qPrintable(core.database()->lastError()));
            QVERIFY2(core.database()->upsertTrack(rockCandidate), qPrintable(core.database()->lastError()));
            QVERIFY2(core.database()->upsertTrack(jazzCandidate), qPrintable(core.database()->lastError()));
            core.database()->setSetting(QStringLiteral("radio.batchSize"), QStringLiteral("3"));
            core.setRadioAnchorMode(QStringLiteral("drift"));
            auto windowOwner = coreRuntime.makeWindow();
            MainWindow &window = *windowOwner;

            Track sentinel;
            sentinel.path = QStringLiteral("/sentinel.wav");
            core.player()->resetQueue({sentinel}, 0);
            QVERIFY(!core.startRadio(QStringList{first.path, missing, second.path}));
            QCOMPARE(core.player()->queue().size(), 1);
            QCOMPARE(core.player()->queue().first().path, sentinel.path);
            QVERIFY(!core.player()->radioActive());

            QSignalSpy loading(&core, &AppCore::radioLoadingChanged);
            QVERIFY(core.startRadio(QStringList{QString(), first.path, second.path, first.path}));
            QTRY_VERIFY_WITH_TIMEOUT(!loading.isEmpty() && !loading.last().at(0).toBool(), 10000);

            const QJsonObject state = QJsonDocument::fromJson(
                core.settings()->setting(QStringLiteral("radio.session.state")).toUtf8()).object();
            QCOMPARE(state.value(QStringLiteral("kind")).toString(), QStringLiteral("seeded"));
            QCOMPARE(state.value(QStringLiteral("seedPath")).toString(), first.path);
            QCOMPARE(state.value(QStringLiteral("anchorMode")).toString(), QStringLiteral("drift"));
            const QJsonArray savedSeeds = state.value(QStringLiteral("seedPaths")).toArray();
            QCOMPARE(savedSeeds, (QJsonArray{first.path, second.path}));
            QCOMPARE(core.player()->queue().first().path, first.path);
            QVERIFY(!std::any_of(core.player()->queue().cbegin() + 1, core.player()->queue().cend(),
                                 [&second](const Track &track) { return track.path == second.path; }));
            QStringList queuedPaths;
            for (const Track &track : core.player()->queue()) {
                queuedPaths.push_back(track.path);
            }
            QVERIFY(queuedPaths.contains(rockCandidate.path));
            QVERIFY(queuedPaths.contains(jazzCandidate.path));
            window.saveQueueState();
            QVERIFY(coreRuntime.drain());
            core.player()->setRadioActive(false);
            core.player()->setRadioProvider({});
            core.player()->stop();
        }

        NavigationFixture restoredRuntime;
        QVERIFY2(restoredRuntime.start(), qPrintable(restoredRuntime.startupError()));
        AppCore &restored = restoredRuntime.core();
        restoredRuntime.showWindow();
        QTRY_VERIFY_WITH_TIMEOUT(restored.player()->radioActive(), 5000);
        QCOMPARE(restored.player()->queue().first().path, first.path);
        const QJsonObject restoredState = QJsonDocument::fromJson(
            restored.settings()->setting(QStringLiteral("radio.session.state")).toUtf8()).object();
        QCOMPARE(restoredState.value(QStringLiteral("anchorMode")).toString(), QStringLiteral("drift"));
        QCOMPARE(restoredState.value(QStringLiteral("seedPaths")).toArray(), (QJsonArray{first.path, second.path}));
        restored.player()->setRadioActive(false);
        restored.player()->setRadioProvider({});
        restored.player()->stop();
        restoredRuntime.releaseWindow();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCoreApplication::processEvents();
    }

    void trackTableRadioMenuEmitsSelectedTracksInRowOrder()
    {
        TrackTable table;
        Track first;
        first.path = QStringLiteral("/first.flac");
        Track second;
        second.path = QStringLiteral("/second.flac");
        Track third;
        third.path = QStringLiteral("/third.flac");
        table.setTracks({first, second, third});
        table.resize(700, 260);
        table.show();
        QVERIFY(QTest::qWaitForWindowExposed(&table));
        QTableView *view = &table;
        view->selectionModel()->clearSelection();
        for (const int row : {2, 0, 1}) {
            view->selectionModel()->select(view->model()->index(row, 0),
                                           QItemSelectionModel::Select | QItemSelectionModel::Rows);
        }
        view->selectionModel()->setCurrentIndex(view->model()->index(1, 0), QItemSelectionModel::NoUpdate);

        QSignalSpy startSpy(&table, &TrackTable::startRadioRequested);
        bool sawAction = false;
        QTimer::singleShot(0, [&]() {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (menu == nullptr) {
                return;
            }
            for (QAction *action : menu->actions()) {
                if (action->text() == QStringLiteral("Start Radio (3)")) {
                    sawAction = true;
                    action->trigger();
                    break;
                }
            }
            menu->close();
        });

        const QRect rowRect = view->visualRect(view->model()->index(1, 0));
        QVERIFY(QMetaObject::invokeMethod(view, "customContextMenuRequested",
                                          Qt::DirectConnection,
                                          Q_ARG(QPoint, rowRect.center())));
        QVERIFY(sawAction);
        QCOMPARE(startSpy.count(), 1);
        const QVector<Track> tracks = qvariant_cast<QVector<Track>>(startSpy.first().at(0));
        QCOMPARE(tracks.size(), 3);
        QCOMPARE(tracks.at(0).path, first.path);
        QCOMPARE(tracks.at(1).path, second.path);
        QCOMPARE(tracks.at(2).path, third.path);
    }

    void savedQueueLimitsDefaultToFifteenUnlessUnlimited()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;

        QCOMPARE(window.savedQueueLimitSetting(), 15);
        QCOMPARE(window.radioSavedQueueLimitSetting(), 15);
        QVERIFY(!window.savedQueueUnlimitedSetting());
        QVERIFY(!window.radioSavedQueueUnlimitedSetting());

        window.m_state->setSetting(QStringLiteral("queue.savedQueueUnlimited"), QStringLiteral("1"));
        window.m_state->setSetting(QStringLiteral("queue.radioSavedQueueUnlimited"), QStringLiteral("true"));
        QCOMPARE(window.savedQueueLimitSetting(), 0);
        QCOMPARE(window.radioSavedQueueLimitSetting(), 0);
        QVERIFY(window.savedQueueUnlimitedSetting());
        QVERIFY(window.radioSavedQueueUnlimitedSetting());

        window.m_state->setSetting(QStringLiteral("queue.savedQueueUnlimited"), QStringLiteral("0"));
        window.m_state->setSetting(QStringLiteral("queue.radioSavedQueueUnlimited"), QStringLiteral("0"));
        QCOMPARE(window.savedQueueLimitSetting(), 15);
        QCOMPARE(window.radioSavedQueueLimitSetting(), 15);
    }

    void restoringSavedQueueKeepsTheDisplacedQueue()
    {
        NavigationFixture coreRuntime([] { return new RuntimeTest::InertPlayback; });
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        window.m_state->removeSetting(QStringLiteral("queue.snapshots"));

        const auto makeTrack = [](const QString &path) {
            Track track;
            track.path = path;
            return track;
        };
        const Track displacedOne = makeTrack(m_stateRoot.filePath(QStringLiteral("displaced-one.wav")));
        const Track displacedTwo = makeTrack(m_stateRoot.filePath(QStringLiteral("displaced-two.wav")));
        const Track restored = makeTrack(m_stateRoot.filePath(QStringLiteral("restored.wav")));
        const Track restoredTwo = makeTrack(m_stateRoot.filePath(QStringLiteral("restored-two.wav")));
        QVERIFY(writeSilentWav(displacedOne.path));
        QVERIFY(writeSilentWav(displacedTwo.path));
        QVERIFY(writeSilentWav(restored.path));
        QVERIFY(writeSilentWav(restoredTwo.path));

        window.m_player->resetQueue({restored, restoredTwo}, 0);
        QVERIFY(coreRuntime.drain());
        window.markQueueAsSpontaneous(QStringLiteral("queue:restored"));
        QVERIFY(coreRuntime.drain());
        window.snapshotCurrentQueueAsPrevious();
        QVERIFY(coreRuntime.drain());

        window.m_player->resetQueue({displacedOne, displacedTwo}, 0);
        QVERIFY(coreRuntime.drain());
        window.markQueueAsSpontaneous(QStringLiteral("queue:displaced"));
        QVERIFY(coreRuntime.drain());

        QTimer dismiss;
        bool accepted = false;
        connect(&dismiss, &QTimer::timeout, [&accepted, &dismiss]() {
            auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
            if (dialog == nullptr) return;
            accepted = true;
            dismiss.stop();
            dialog->accept();
        });
        dismiss.start(10);
        window.restorePreviousQueue();
        dismiss.stop();
        QVERIFY(accepted);
        QVERIFY(coreRuntime.drain());

        QCOMPARE(trackPaths(window.m_player->queue()), (QStringList{restored.path, restoredTwo.path}));
        const QJsonObject root = window.loadQueueSnapshotsRoot();
        QStringList backlogIds;
        for (const QJsonValue &value : root.value(QStringLiteral("backlog")).toArray()) {
            backlogIds.push_back(value.toObject().value(QStringLiteral("id")).toString());
        }
        QVERIFY(backlogIds.contains(QStringLiteral("queue:displaced")));
        QVERIFY(!backlogIds.contains(QStringLiteral("queue:restored")));
    }

    void radioSnapshotsAreTaggedAndLabeled()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        window.m_state->removeSetting(QStringLiteral("queue.snapshots"));

        Track track;
        track.path = QStringLiteral("/music/radio-seed.flac");
        track.title = QStringLiteral("Radio Seed");
        track.artistName = QStringLiteral("Artist");
        Track track2 = track;
        track2.path = QStringLiteral("/music/radio-seed-2.flac");
        window.m_player->resetQueue({track, track2}, 0);
        QVERIFY(coreRuntime.drain());
        window.markQueueAsSpontaneous(QStringLiteral("queue:radio-test"));
        QVERIFY(coreRuntime.drain());

        window.snapshotCurrentQueueAsPrevious(QStringLiteral("radio"));
        QVERIFY(coreRuntime.drain());

        const QJsonObject root = window.loadQueueSnapshotsRoot();
        const QJsonArray radioBacklog = root.value(QStringLiteral("radioBacklog")).toArray();
        QCOMPARE(root.value(QStringLiteral("backlog")).toArray().size(), 0);
        QCOMPARE(radioBacklog.size(), 1);
        const QJsonObject snapshot = radioBacklog.at(0).toObject();
        QCOMPARE(snapshot.value(QStringLiteral("source")).toString(), QStringLiteral("radio"));
        QCOMPARE(snapshot.value(QStringLiteral("name")).toString(), QString());

        const QString timestamp = QDateTime::fromSecsSinceEpoch(snapshot.value(QStringLiteral("savedAt")).toVariant().toLongLong())
                                      .toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss"));
        const QVector<SavedQueuePlaylistEntry> entries = window.savedQueuePlaylistEntries();
        QCOMPARE(entries.size(), 1);
        QCOMPARE(entries.at(0).name, QStringLiteral("Radio session %1").arg(timestamp));
    }

    void radioSnapshotsUseSeparateFifteenEntryBucket()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        window.m_state->removeSetting(QStringLiteral("queue.snapshots"));
        window.m_state->setSetting(QStringLiteral("queue.savedQueueUnlimited"), QStringLiteral("0"));
        window.m_state->setSetting(QStringLiteral("queue.radioSavedQueueUnlimited"), QStringLiteral("0"));

        for (int i = 0; i < 17; ++i) {
            Track track;
            track.path = QStringLiteral("/music/regular-%1.flac").arg(i);
            track.title = QStringLiteral("Regular %1").arg(i);
            track.artistName = QStringLiteral("Artist");
            Track track2 = track;
            track2.path = QStringLiteral("/music/regular-%1-b.flac").arg(i);
            window.m_player->resetQueue({track, track2}, 0);
            QVERIFY(coreRuntime.drain());
            window.markQueueAsSpontaneous(QStringLiteral("queue:regular-%1").arg(i));
            QVERIFY(coreRuntime.drain());
            window.snapshotCurrentQueueAsPrevious();
            QVERIFY(coreRuntime.drain());
        }
        for (int i = 0; i < 17; ++i) {
            Track track;
            track.path = QStringLiteral("/music/radio-%1.flac").arg(i);
            track.title = QStringLiteral("Radio %1").arg(i);
            track.artistName = QStringLiteral("Artist");
            Track track2 = track;
            track2.path = QStringLiteral("/music/radio-%1-b.flac").arg(i);
            window.m_player->resetQueue({track, track2}, 0);
            QVERIFY(coreRuntime.drain());
            window.markQueueAsSpontaneous(QStringLiteral("queue:radio-%1").arg(i));
            QVERIFY(coreRuntime.drain());
            window.snapshotCurrentQueueAsPrevious(QStringLiteral("radio"));
            QVERIFY(coreRuntime.drain());
        }

        const QJsonObject root = window.loadQueueSnapshotsRoot();
        const QJsonArray backlog = root.value(QStringLiteral("backlog")).toArray();
        const QJsonArray radioBacklog = root.value(QStringLiteral("radioBacklog")).toArray();
        QCOMPARE(backlog.size(), 15);
        QCOMPARE(radioBacklog.size(), 15);
        QCOMPARE(backlog.at(0).toObject().value(QStringLiteral("id")).toString(), QStringLiteral("queue:regular-16"));
        QCOMPARE(backlog.at(14).toObject().value(QStringLiteral("id")).toString(), QStringLiteral("queue:regular-2"));
        QCOMPARE(radioBacklog.at(0).toObject().value(QStringLiteral("id")).toString(), QStringLiteral("queue:radio-16"));
        QCOMPARE(radioBacklog.at(14).toObject().value(QStringLiteral("id")).toString(), QStringLiteral("queue:radio-2"));
        for (const QJsonValue &value : radioBacklog) {
            QCOMPARE(value.toObject().value(QStringLiteral("source")).toString(), QStringLiteral("radio"));
        }
    }

    void radioAddsUsePlayNextPolicy()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;

        const auto makeTrack = [](const QString &path) {
            Track track;
            track.path = path;
            return track;
        };
        const Track current = makeTrack(QStringLiteral("/music/current.flac"));
        const Track radioPickOne = makeTrack(QStringLiteral("/music/radio-pick-one.flac"));
        const Track radioPickTwo = makeTrack(QStringLiteral("/music/radio-pick-two.flac"));
        const Track firstAddOne = makeTrack(QStringLiteral("/music/first-add-one.flac"));
        const Track firstAddTwo = makeTrack(QStringLiteral("/music/first-add-two.flac"));
        const Track secondAddOne = makeTrack(QStringLiteral("/music/second-add-one.flac"));
        const Track secondAddTwo = makeTrack(QStringLiteral("/music/second-add-two.flac"));
        const Track regularAdd = makeTrack(QStringLiteral("/music/regular-add.flac"));
        const Track savedAddOne = makeTrack(QStringLiteral("/music/saved-add-one.flac"));
        const Track savedAddTwo = makeTrack(QStringLiteral("/music/saved-add-two.flac"));
        const auto queuePaths = [&window] {
            QStringList paths;
            for (const Track &track : window.m_player->queue()) {
                paths.append(track.path);
            }
            return paths;
        };

        window.m_player->resetQueue({savedAddOne, savedAddTwo}, 0);
        QVERIFY(coreRuntime.drain());
        window.markQueueAsSpontaneous(QStringLiteral("queue:saved-add"));
        QVERIFY(coreRuntime.drain());
        const QJsonObject savedSnapshot = window.queueSnapshotObject(QStringLiteral("saved queue"));
        QJsonObject snapshotRoot = window.loadQueueSnapshotsRoot();
        QJsonArray savedQueues = snapshotRoot.value(QStringLiteral("saved")).toArray();
        savedQueues.append(savedSnapshot);
        snapshotRoot.insert(QStringLiteral("saved"), savedQueues);
        writeSnapshotRoot(window, snapshotRoot);
        QVERIFY(coreRuntime.drain());
        const QString savedId = savedSnapshot.value(QStringLiteral("id")).toString();
        QVERIFY(!savedId.isEmpty());

        window.m_player->resetQueue({current, radioPickOne, radioPickTwo}, 0, 1);
        QVERIFY(coreRuntime.drain());
        QTRY_COMPARE(window.m_player->queueIndex(), 0);
        window.m_player->setRadioActive(true);
        QVERIFY(coreRuntime.drain());
        QTRY_VERIFY(window.m_player->radioActive());

        window.enqueueTracksFromMenu({firstAddOne, firstAddTwo}, QueueAddMode::Append, false);
        QVERIFY(coreRuntime.drain());
        QTRY_COMPARE(queuePaths(), (QStringList{
            current.path, firstAddOne.path, firstAddTwo.path, radioPickOne.path, radioPickTwo.path,
        }));
        QTRY_COMPARE(window.m_player->playNextInsertIndex(), 3);

        window.enqueueTracksFromMenu({secondAddOne, secondAddTwo}, QueueAddMode::Append, false);
        QVERIFY(coreRuntime.drain());
        QTRY_COMPARE(queuePaths(), (QStringList{
            current.path, firstAddOne.path, firstAddTwo.path,
            secondAddOne.path, secondAddTwo.path, radioPickOne.path, radioPickTwo.path,
        }));
        QTRY_COMPARE(window.m_player->playNextInsertIndex(), 5);

        window.addQueueSnapshotByIdToQueue(savedId);
        QVERIFY(coreRuntime.drain());
        QTRY_COMPARE(queuePaths(), (QStringList{
            current.path, firstAddOne.path, firstAddTwo.path,
            secondAddOne.path, secondAddTwo.path, savedAddOne.path, savedAddTwo.path,
            radioPickOne.path, radioPickTwo.path,
        }));
        QTRY_COMPARE(window.m_player->playNextInsertIndex(), 7);

        window.m_player->setRadioActive(false);
        QVERIFY(coreRuntime.drain());
        QVERIFY(!window.m_player->radioActive());
        window.enqueueTracksFromMenu({regularAdd}, QueueAddMode::Append, false);
        QVERIFY(coreRuntime.drain());
        QTRY_COMPARE(queuePaths(), (QStringList{
            current.path, firstAddOne.path, firstAddTwo.path,
            secondAddOne.path, secondAddTwo.path, savedAddOne.path, savedAddTwo.path,
            radioPickOne.path, radioPickTwo.path, regularAdd.path,
        }));
    }

    void unlimitedSavedQueueTogglesDisableTrimming()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        window.m_state->removeSetting(QStringLiteral("queue.snapshots"));
        window.m_state->setSetting(QStringLiteral("queue.savedQueueUnlimited"), QStringLiteral("1"));
        window.m_state->setSetting(QStringLiteral("queue.radioSavedQueueUnlimited"), QStringLiteral("1"));

        for (int i = 0; i < 17; ++i) {
            Track regularTrack;
            regularTrack.path = QStringLiteral("/music/unlimited-regular-%1.flac").arg(i);
            regularTrack.title = QStringLiteral("Unlimited Regular %1").arg(i);
            regularTrack.artistName = QStringLiteral("Artist");
            Track regularTrack2 = regularTrack;
            regularTrack2.path = QStringLiteral("/music/unlimited-regular-%1-b.flac").arg(i);
            window.m_player->resetQueue({regularTrack, regularTrack2}, 0);
            QVERIFY(coreRuntime.drain());
            window.markQueueAsSpontaneous(QStringLiteral("queue:unlimited-regular-%1").arg(i));
            QVERIFY(coreRuntime.drain());
            window.snapshotCurrentQueueAsPrevious();
            QVERIFY(coreRuntime.drain());

            Track radioTrack;
            radioTrack.path = QStringLiteral("/music/unlimited-radio-%1.flac").arg(i);
            radioTrack.title = QStringLiteral("Unlimited Radio %1").arg(i);
            radioTrack.artistName = QStringLiteral("Artist");
            Track radioTrack2 = radioTrack;
            radioTrack2.path = QStringLiteral("/music/unlimited-radio-%1-b.flac").arg(i);
            window.m_player->resetQueue({radioTrack, radioTrack2}, 0);
            QVERIFY(coreRuntime.drain());
            window.markQueueAsSpontaneous(QStringLiteral("queue:unlimited-radio-%1").arg(i));
            QVERIFY(coreRuntime.drain());
            window.snapshotCurrentQueueAsPrevious(QStringLiteral("radio"));
            QVERIFY(coreRuntime.drain());
        }

        const QJsonObject root = window.loadQueueSnapshotsRoot();
        QCOMPARE(root.value(QStringLiteral("backlog")).toArray().size(), 17);
        QCOMPARE(root.value(QStringLiteral("radioBacklog")).toArray().size(), 17);
    }

    void legacyRadioSnapshotsMoveOutOfRegularBacklog()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        window.m_state->removeSetting(QStringLiteral("queue.snapshots"));

        Track radioTrack;
        radioTrack.path = QStringLiteral("/music/legacy-radio.flac");
        radioTrack.title = QStringLiteral("Legacy Radio");
        radioTrack.artistName = QStringLiteral("Artist");
        Track radioTrack2 = radioTrack;
        radioTrack2.path = QStringLiteral("/music/legacy-radio-2.flac");
        window.m_player->resetQueue({radioTrack, radioTrack2}, 0);
        QVERIFY(coreRuntime.drain());
        window.markQueueAsSpontaneous(QStringLiteral("queue:legacy-radio"));
        QVERIFY(coreRuntime.drain());
        const QJsonObject legacyRadio = window.queueSnapshotObject(QString(), QStringLiteral("radio"));

        Track regularTrack;
        regularTrack.path = QStringLiteral("/music/legacy-regular.flac");
        regularTrack.title = QStringLiteral("Legacy Regular");
        regularTrack.artistName = QStringLiteral("Artist");
        Track regularTrack2 = regularTrack;
        regularTrack2.path = QStringLiteral("/music/legacy-regular-2.flac");
        window.m_player->resetQueue({regularTrack, regularTrack2}, 0);
        QVERIFY(coreRuntime.drain());
        window.markQueueAsSpontaneous(QStringLiteral("queue:legacy-regular"));
        QVERIFY(coreRuntime.drain());
        const QJsonObject legacyRegular = window.queueSnapshotObject(QString());

        QJsonArray legacyBacklog;
        legacyBacklog.append(legacyRadio);
        legacyBacklog.append(legacyRegular);
        QJsonObject legacyRoot;
        legacyRoot.insert(QStringLiteral("backlog"), legacyBacklog);
        writeSnapshotRoot(window, legacyRoot);
        QVERIFY(coreRuntime.drain());

        Track newRegularTrack;
        newRegularTrack.path = QStringLiteral("/music/new-regular.flac");
        newRegularTrack.title = QStringLiteral("New Regular");
        newRegularTrack.artistName = QStringLiteral("Artist");
        Track newRegularTrack2 = newRegularTrack;
        newRegularTrack2.path = QStringLiteral("/music/new-regular-2.flac");
        window.m_player->resetQueue({newRegularTrack, newRegularTrack2}, 0);
        QVERIFY(coreRuntime.drain());
        window.markQueueAsSpontaneous(QStringLiteral("queue:new-regular"));
        QVERIFY(coreRuntime.drain());
        window.snapshotCurrentQueueAsPrevious();
        QVERIFY(coreRuntime.drain());

        const QJsonObject root = window.loadQueueSnapshotsRoot();
        const QJsonArray backlog = root.value(QStringLiteral("backlog")).toArray();
        const QJsonArray radioBacklog = root.value(QStringLiteral("radioBacklog")).toArray();
        QCOMPARE(backlog.size(), 2);
        QCOMPARE(radioBacklog.size(), 1);
        QCOMPARE(backlog.at(0).toObject().value(QStringLiteral("id")).toString(), QStringLiteral("queue:new-regular"));
        QCOMPARE(backlog.at(1).toObject().value(QStringLiteral("id")).toString(), QStringLiteral("queue:legacy-regular"));
        QCOMPARE(radioBacklog.at(0).toObject().value(QStringLiteral("id")).toString(), QStringLiteral("queue:legacy-radio"));
    }

    void legacySnapshotsKeepFallbackLabel()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        window.m_state->removeSetting(QStringLiteral("queue.snapshots"));

        Track track;
        track.path = QStringLiteral("/music/legacy.flac");
        track.title = QStringLiteral("Legacy");
        track.artistName = QStringLiteral("Artist");
        window.m_player->resetQueue({track}, 0);
        QVERIFY(coreRuntime.drain());
        window.markQueueAsSpontaneous(QStringLiteral("queue:legacy-test"));
        QVERIFY(coreRuntime.drain());

        QJsonObject snapshot = window.queueSnapshotObject(QString());
        snapshot.insert(QStringLiteral("id"), QStringLiteral("queue:legacy-test"));
        snapshot.insert(QStringLiteral("savedAt"), 1'234'567'890);
        QJsonArray backlog;
        backlog.append(snapshot);
        QJsonObject root;
        root.insert(QStringLiteral("backlog"), backlog);
        writeSnapshotRoot(window, root);
        QVERIFY(coreRuntime.drain());

        const QVector<SavedQueuePlaylistEntry> entries = window.savedQueuePlaylistEntries();
        QCOMPARE(entries.size(), 1);
        QCOMPARE(entries.at(0).name, QStringLiteral("saved queue 1"));
    }

    void musicExplorerKeepsMainPanelNavigationActive()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        for (int index = 0; index < 2; ++index) {
            Track track;
            track.path = QDir(qEnvironmentVariable("MUZAITEN_STATE_ROOT")).filePath(QStringLiteral("artist-%1.wav").arg(index));
            QVERIFY(writeSilentWav(track.path));
            track.parentDir = QFileInfo(track.path).absolutePath();
            track.filename = QFileInfo(track.path).fileName();
            track.title = QStringLiteral("Track %1").arg(index);
            track.artistName = track.albumArtistName = index == 0 ? QStringLiteral("Artist One") : QStringLiteral("Artist Two");
            track.albumTitle = QStringLiteral("Album %1").arg(index);
            QVERIFY2(core.database()->upsertTrack(track), qPrintable(core.database()->lastError()));
        }
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        window.resize(900, 640);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QTRY_COMPARE(window.m_artistSidebar->rowCount(), 2);
        window.switchMainView(MainView::LibraryMusicExplorer);
        QVERIFY(window.m_musicExplorerView != nullptr);

        window.m_panelSearch->setActivePanel(MainPanelId::Artists, true);
        auto *artistList = window.m_artistSidebar->navigationWidget();
        QVERIFY(artistList->hasFocus());
        QCOMPARE(window.m_artistSidebar->currentRow(), 0);

        QTest::keyClick(artistList, Qt::Key_J);
        QCOMPARE(window.m_artistSidebar->currentRow(), 1);

        QTest::keyClick(artistList, Qt::Key_L);
        QCOMPARE(window.m_panelSearch->activePanel(), MainPanelId::Albums);
        QVERIFY(window.m_musicExplorerView->hasFocus());

        QTest::keyClick(window.m_musicExplorerView, Qt::Key_H);
        QCOMPARE(window.m_panelSearch->activePanel(), MainPanelId::Artists);
        QVERIFY(artistList->hasFocus());
    }

    void explorerKeysFollowTheUsersBindings()
    {
        using namespace ExplorerAction;
        QVector<Track> tracks;
        for (const QString &name : {QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("c")}) {
            Track track;
            track.path = QStringLiteral("/library/%1.flac").arg(name);
            track.filename = name + QStringLiteral(".flac");
            track.title = name;
            tracks.push_back(track);
        }
        FileExplorerView view;
        view.setMode(FileExplorerMode::Library);
        view.setLibraryEntries({}, tracks);
        view.setKeyBindingProfileName(QStringLiteral("vim"));
        auto *tree = view.findChild<QTreeWidget *>();
        QVERIFY(tree != nullptr);
        QCOMPARE(tree->topLevelItemCount(), 3);
        tree->setCurrentItem(tree->topLevelItem(0));
        QSignalSpy adds(&view, &FileExplorerView::addToQueueRequested);
        QSignalSpy plays(&view, &FileExplorerView::trackActivated);

        // Keys the user gives an action run it ahead of the explorer's own
        // handling of those keys.
        view.setKeyBindingOverrides({{QString::fromLatin1(AddToQueue),
                                      {QKeySequence(Qt::Key_Return), QKeySequence(Qt::Key_Slash), QKeySequence(Qt::Key_G),
                                       QKeySequence(Qt::ControlModifier | Qt::Key_Z)}}});
        QTest::keyClick(tree, Qt::Key_Return);
        QTest::keyClick(tree, Qt::Key_Slash);
        QTest::keyClick(tree, Qt::Key_G);
        QTest::keyClick(tree, Qt::Key_Z, Qt::ControlModifier);
        QCOMPARE(adds.count(), 4);
        QCOMPARE(plays.count(), 0);
        // A binding with a modifier needs the modifier.
        QTest::keyClick(tree, Qt::Key_Z);
        QCOMPARE(adds.count(), 4);

        // A key taken off an action does nothing.
        view.setKeyBindingOverrides({{QString::fromLatin1(MoveDown), {}}});
        QTest::keyClick(tree, Qt::Key_J);
        QCOMPARE(tree->currentItem(), tree->topLevelItem(0));

        // The vim preset's G goes to the bottom and gg back to the top.
        QTest::keyClick(tree, Qt::Key_G, Qt::ShiftModifier);
        QCOMPARE(tree->currentItem(), tree->topLevelItem(2));
        QTest::keyClick(tree, Qt::Key_G);
        QTest::keyClick(tree, Qt::Key_G);
        QCOMPARE(tree->currentItem(), tree->topLevelItem(0));

        // Losing focus drops a half-typed chord.
        QTest::keyClick(tree, Qt::Key_G, Qt::ShiftModifier);
        QTest::keyClick(tree, Qt::Key_G);
        QFocusEvent focusOut(QEvent::FocusOut, Qt::ActiveWindowFocusReason);
        QCoreApplication::sendEvent(tree, &focusOut);
        QTest::keyClick(tree, Qt::Key_G);
        QCOMPARE(tree->currentItem(), tree->topLevelItem(2));

        // A modifier pressed between a chord's keys does not break it.
        view.setKeyBindingOverrides(keyBindingOverridesFromJson(QStringLiteral(R"({"add_to_queue":["G, Ctrl+J"]})"),
                                                                *keyBindingScope(QString::fromLatin1(KeyBindingScopeId::Explorer))));
        tree->setCurrentItem(tree->topLevelItem(0));
        adds.clear();
        QTest::keyClick(tree, Qt::Key_G);
        QTest::keyPress(tree, Qt::Key_Control);
        QTest::keyClick(tree, Qt::Key_J, Qt::ControlModifier);
        QTest::keyRelease(tree, Qt::Key_Control, Qt::ControlModifier);
        QCOMPARE(adds.count(), 1);
    }

    void savedQueueKeysApplyWhenTheQueueScreenIsBuilt()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        window.m_state->setSetting(QStringLiteral("queueScreen.keyBindingOverrides"),
                                   QStringLiteral(R"({"move_item_down":["Ctrl+J"]})"));
        const QVector<Track> tracks = syntheticQueueTracks(3);
        window.m_player->resetQueue(tracks);
        QVERIFY(coreRuntime.drain());
        window.syncQueueState();
        window.resize(900, 640);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        window.switchMainView(MainView::Queue);
        QueueScreen *screen = window.ensureQueueScreen();
        auto *view = screen->findChild<QTableView *>();
        QVERIFY(view != nullptr);
        auto *table = screen->findChild<QueueTable *>();
        QVERIFY(table != nullptr);
        table->setCurrentRow(0);

        QTest::keyClick(view, Qt::Key_J, Qt::ControlModifier);
        QVERIFY(coreRuntime.drain());
        QTRY_COMPARE(window.m_player->queue().at(1).path, tracks.at(0).path);
        QTest::keyClick(view, Qt::Key_N, Qt::ShiftModifier);
        QVERIFY(coreRuntime.drain());
        QTRY_COMPARE(window.m_player->queue().at(1).path, tracks.at(0).path);
    }

    void sidebarQueueShiftNAndShiftPReorderTheQueue()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        window.resize(900, 640);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        const QVector<Track> tracks = syntheticQueueTracks(3);
        window.m_player->resetQueue(tracks);
        QVERIFY(coreRuntime.drain());
        window.syncQueueState();
        window.switchMainView(MainView::LibraryPanels);

        window.m_panelSearch->setActivePanel(MainPanelId::Queue, true);
        QWidget *queue = window.m_rightSidebar->queueNavigationWidget();
        QVERIFY(queue->hasFocus());
        window.m_rightSidebar->setQueueCurrentRow(1);

        QTest::keyClick(queue, Qt::Key_N, Qt::ShiftModifier);
        QVERIFY(coreRuntime.drain());
        QTRY_COMPARE(window.m_player->queue().at(2).path, tracks.at(1).path);
        QTRY_COMPARE(window.m_rightSidebar->queueCurrentRow(), 2);

        QTest::keyClick(queue, Qt::Key_P, Qt::ShiftModifier);
        QVERIFY(coreRuntime.drain());
        QTest::keyClick(queue, Qt::Key_P, Qt::ShiftModifier);
        QVERIFY(coreRuntime.drain());
        QTRY_COMPARE(window.m_player->queue().at(0).path, tracks.at(1).path);
        QTRY_COMPARE(window.m_rightSidebar->queueCurrentRow(), 0);
    }

    void trackAnnotationsSurviveOtherContextLoads()
    {
        const QString flaggedPath = QStringLiteral("/virtual/library/flagged.wav");
        const QString plainPath = QStringLiteral("/virtual/library/plain.wav");
        Track flagged;
        flagged.path = flaggedPath;
        Track plain;
        plain.path = plainPath;

        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        AppCore &core = coreRuntime.core();
        QVERIFY(core.database()->setTrackFlag(flaggedPath, Database::TrackFlag::NeverRadio, true));

        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        QVERIFY(coreRuntime.drain());
        window.m_trackFlags.clear();

        QObject firstContext;
        QObject secondContext;
        window.loadTrackAnnotations({flagged}, &firstContext);
        window.loadTrackAnnotations({plain}, &secondContext);
        QVERIFY(coreRuntime.drain());
        QTRY_VERIFY(window.cachedTrackFlag(flaggedPath, QStringLiteral("never_radio")) == true);

        window.m_trackFlags.remove(flaggedPath);
        QObject thirdContext;
        window.loadTrackAnnotations({flagged}, &thirdContext);
        window.applyTrackFlag(plain, QStringLiteral("no_learn"), true);
        QVERIFY(coreRuntime.drain());
        QTRY_VERIFY(window.cachedTrackFlag(flaggedPath, QStringLiteral("never_radio")) == true);
    }

    void trackAnnotationsSupersedeWithEmptySelection()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        Track flagged;
        flagged.path = QStringLiteral("/virtual/library/flagged.wav");
        QVERIFY(coreRuntime.core().database()->setTrackFlag(flagged.path, Database::TrackFlag::NeverRadio, true));

        auto window = coreRuntime.makeWindow();
        QObject context;
        window->loadTrackAnnotations({flagged}, &context);
        window->loadTrackAnnotations({}, &context);
        QVERIFY(coreRuntime.drain());
        QVERIFY(!window->cachedTrackFlag(flagged.path, QStringLiteral("never_radio")));
    }

    void revealSelectsPlayingTrackAfterArtistChange_data()
    {
        QTest::addColumn<bool>("musicExplorer");
        QTest::newRow("library panels") << false;
        QTest::newRow("music explorer") << true;
    }

    void revealSelectsPlayingTrackAfterArtistChange()
    {
        QFETCH(bool, musicExplorer);
        QTemporaryDir libraryRoot;
        QVERIFY(libraryRoot.isValid());
        const Track oldArtistTrack = libraryTrack(libraryRoot.filePath(QStringLiteral("old.wav")),
                                                  QStringLiteral("Artist A"), QStringLiteral("Album A"),
                                                  QStringLiteral("A1"), 1);
        const Track firstPlayed = libraryTrack(libraryRoot.filePath(QStringLiteral("played-1.wav")),
                                               QStringLiteral("Artist B"), QStringLiteral("Album B"),
                                               QStringLiteral("B1"), 1);
        const Track secondPlayed = libraryTrack(libraryRoot.filePath(QStringLiteral("played-2.wav")),
                                                QStringLiteral("Artist B"), QStringLiteral("Album B"),
                                                QStringLiteral("B2"), 2);

        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        AppCore &core = coreRuntime.core();
        for (const Track &track : {oldArtistTrack, firstPlayed, secondPlayed}) {
            QVERIFY2(core.database()->upsertTrack(track), qPrintable(core.database()->lastError()));
        }

        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        window.resize(1000, 700);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QTRY_COMPARE(window.m_artistSidebar->rowCount(), 2);
        window.showDemoArtist(QStringLiteral("Artist A"));
        QTRY_COMPARE(window.m_artistSidebar->currentArtistName(), QStringLiteral("Artist A"));
        QTRY_COMPARE(window.m_trackTable->rowCount(), 1);
        if (musicExplorer) {
            window.switchMainView(MainView::LibraryMusicExplorer);
            QVERIFY(window.m_musicExplorerView != nullptr);
            QTRY_COMPARE(window.m_musicExplorerView->rowCount(), 1);
        }

        window.m_player->resetQueue({secondPlayed}, 0);
        QVERIFY(coreRuntime.drain());
        window.revealTrackInLibrary(secondPlayed);
        QTRY_COMPARE(window.m_artistSidebar->currentArtistName(), QStringLiteral("Artist B"));

        if (musicExplorer) {
            MusicExplorerView *view = window.m_musicExplorerView;
            QVERIFY(view != nullptr);
            QTRY_COMPARE(view->expandedAlbumTitle(), QStringLiteral("Album B"));
            TrackTable *table = view->inlineTrackTableForTests();
            QVERIFY(table != nullptr);
            QTRY_COMPARE(table->rowCount(), 2);
            QTRY_COMPARE(table->currentRow(), 1);
            QCOMPARE(table->searchDocuments().at(1).fields.first().text, QStringLiteral("B2"));
        } else {
            QTRY_COMPARE(window.m_trackTable->rowCount(), 2);
            QTRY_COMPARE(window.m_trackTable->currentRow(), 1);
            QCOMPARE(window.m_trackTable->searchDocuments().at(1).fields.first().text,
                     QStringLiteral("B2"));
        }
    }

    void playlistQueueSyncKeepsCursorAcrossUnresolvedItems()
    {
        QTemporaryDir libraryRoot;
        QVERIFY(libraryRoot.isValid());
        const Track first = libraryTrack(libraryRoot.filePath(QStringLiteral("first.wav")),
                                         QStringLiteral("Artist"), QStringLiteral("Album"),
                                         QStringLiteral("First"), 1);
        const Track second = libraryTrack(libraryRoot.filePath(QStringLiteral("second.wav")),
                                          QStringLiteral("Artist"), QStringLiteral("Album"),
                                          QStringLiteral("Second"), 2);
        const Track third = libraryTrack(libraryRoot.filePath(QStringLiteral("third.wav")),
                                         QStringLiteral("Artist"), QStringLiteral("Album"),
                                         QStringLiteral("Third"), 3);

        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        AppCore &core = coreRuntime.core();
        QVERIFY2(core.database()->upsertTrack(first), qPrintable(core.database()->lastError()));
        QVERIFY2(core.database()->upsertTrack(second), qPrintable(core.database()->lastError()));
        QVERIFY2(core.database()->upsertTrack(third), qPrintable(core.database()->lastError()));

        const qint64 playlistId = core.playlistDatabase()->createPlaylist(QStringLiteral("Queue source"));
        QVERIFY(playlistId > 0);
        QVector<PlaylistItem> items;
        const auto appendItem = [&items](const QString &path) {
            PlaylistItem item;
            item.trackPath = path;
            item.status = PlaylistItemStatus::Matched;
            items.push_back(item);
        };
        appendItem(first.path);
        appendItem(libraryRoot.filePath(QStringLiteral("unresolved.wav")));
        appendItem(second.path);
        appendItem(third.path);
        QCOMPARE(core.playlistDatabase()->appendItems(playlistId, items).size(), items.size());

        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        window.m_player->resetQueue({first, second, third}, 1);
        core.queueSession()->setQueueIdentity(QStringLiteral("queue:playlist-sync"),
                                              QStringLiteral("playlist"), playlistId,
                                              QStringLiteral("Queue source"));
        QVERIFY(coreRuntime.drain());
        core.player()->presentTrack(second);

        window.syncPlaylistBackedQueue(playlistId);
        QVERIFY(coreRuntime.drain());
        QCOMPARE(trackPaths(window.m_player->queue()), trackPaths({first, second, third}));
        QCOMPARE(window.m_player->queueIndex(), 1);
        QCOMPARE(window.m_player->currentTrack().path, second.path);
    }

    void musicExplorerHCollapsesTracksBeforeMovingPanels()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        window.resize(900, 640);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        window.switchMainView(MainView::LibraryMusicExplorer);
        QVERIFY(window.m_musicExplorerView != nullptr);
        window.m_musicExplorerView->setTrackProvider([](const Album &album, QObject *, std::function<void(QVector<Track>)> done) {
            QVector<Track> tracks;
            for (int i = 0; i < 3; ++i) {
                Track track;
                track.path = QStringLiteral("/music/%1/%2.flac").arg(album.title).arg(i + 1);
                track.title = QStringLiteral("Track %1").arg(i + 1);
                track.artistName = QStringLiteral("Artist");
                track.albumArtistName = QStringLiteral("Artist");
                track.albumTitle = album.title;
                track.trackNumber = i + 1;
                tracks.push_back(track);
            }
            done(std::move(tracks));
        });
        window.m_musicExplorerView->setAlbums({
            {.title = QStringLiteral("One"), .albumArtistName = QStringLiteral("Artist"), .trackCount = 3},
            {.title = QStringLiteral("Two"), .albumArtistName = QStringLiteral("Artist"), .trackCount = 3},
        });

        window.m_panelSearch->setActivePanel(MainPanelId::Albums, true);
        QVERIFY(window.m_musicExplorerView->hasFocus());
        QTest::keyClick(window.m_musicExplorerView, Qt::Key_L);
        QTRY_COMPARE(window.m_panelSearch->activePanel(), MainPanelId::Tracks);
        QTRY_COMPARE(window.m_musicExplorerView->expandedPanelCountForTests(), 1);
        auto *trackTable = window.m_musicExplorerView->trackNavigationWidget();
        QVERIFY(trackTable->hasFocus());

        QTest::keyClick(trackTable, Qt::Key_H);
        QTRY_COMPARE(window.m_panelSearch->activePanel(), MainPanelId::Albums);
        QCOMPARE(window.m_musicExplorerView->expandedPanelCountForTests(), 0);
        QVERIFY(window.m_musicExplorerView->hasFocus());

        QTest::keyClick(window.m_musicExplorerView, Qt::Key_H);
        QCOMPARE(window.m_panelSearch->activePanel(), MainPanelId::Artists);
        QVERIFY(window.m_artistSidebar->navigationWidget()->hasFocus());
    }

    void focusedLibraryAlbumGridUsesActiveSelectionColors()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        [[maybe_unused]] AppCore &core = coreRuntime.core();
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        window.resize(900, 640);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        window.switchMainView(MainView::LibraryMusicExplorer);
        window.switchMainView(MainView::LibraryPanels);
        QVERIFY(window.m_albumGrid != nullptr);

        window.m_panelSearch->setActivePanel(MainPanelId::Albums, true);
        QTRY_VERIFY(window.m_albumGrid->hasFocus());
        window.m_albumGrid->viewport()->setProperty("mainPanelActive", false);

        QVERIFY(SelectionColors::isActiveMainPanel(window.m_albumGrid->viewport()));
    }

    void legacyRemoveMissingTracksBoundsToConfirmedAndActuallyDeleted()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        AppCore &core = coreRuntime.core();

        const auto makeTrack = [](const QString &path, const QString &title) {
            Track t;
            t.path = path;
            t.parentDir = QFileInfo(path).absolutePath();
            t.filename = QFileInfo(path).fileName();
            t.title = title;
            t.artistName = QStringLiteral("Missing Artist");
            t.albumArtistName = t.artistName;
            t.albumTitle = QStringLiteral("Missing Album");
            t.codec = QStringLiteral("flac");
            t.durationMs = 120000;
            return t;
        };
        const QString pathA = QStringLiteral("/missing-race/a.flac");
        const QString pathB = QStringLiteral("/missing-race/b.flac");
        const QString pathC = QStringLiteral("/missing-race/c.flac");
        const Track trackA = makeTrack(pathA, QStringLiteral("Track A"));
        const Track trackB = makeTrack(pathB, QStringLiteral("Track B"));
        const Track trackC = makeTrack(pathC, QStringLiteral("Track C"));

        QVERIFY(core.database()->upsertTrack(trackA));
        QVERIFY(core.database()->upsertTrack(trackB));
        QVERIFY(core.database()->upsertTrack(trackC));
        QCOMPARE(core.database()->markTracksMissing({pathA, pathC}), 2);

        const qint64 playlistId = core.playlistDatabase()->createPlaylist(QStringLiteral("Race List"));
        QVERIFY(playlistId > 0);
        auto makeItem = [](const Track &t) {
            PlaylistItem item;
            item.trackPath = t.path;
            item.titleSnapshot = t.title;
            item.artistSnapshot = t.artistName;
            item.albumSnapshot = t.albumTitle;
            item.durationMs = t.durationMs;
            item.status = PlaylistItemStatus::Matched;
            return item;
        };
        QCOMPARE(core.playlistDatabase()->appendItems(playlistId, {makeItem(trackA), makeItem(trackB), makeItem(trackC)}).size(), 3);
        core.player()->resetQueue({trackA, trackB, trackC}, 0);

        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        window.resize(900, 640);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));

        // 1. Capture {A, C} before confirmation; while the prompt is open, make
        //    A present again and mark unconfirmed B missing. Only C may be
        //    deleted from the library, marked missing in playlists, and removed
        //    from the queue.
        bool confirmedOnce = false;
        QTimer acceptPrompt;
        acceptPrompt.setInterval(10);
        QObject::connect(&acceptPrompt, &QTimer::timeout, &window, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box || confirmedOnce) return;
            acceptPrompt.stop();
            QVERIFY(core.database()->setTracksMissing({pathA}, false).has_value());
            QVERIFY(core.database()->setTracksMissing({pathB}, true).has_value());
            confirmedOnce = true;
            if (auto *yes = box->button(QMessageBox::Yes)) {
                yes->click();
            } else {
                box->done(QMessageBox::Yes);
            }
        });
        acceptPrompt.start();

        window.removeMissingTracks();
        QTRY_VERIFY_WITH_TIMEOUT(confirmedOnce, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(
            window.statusBar()->currentMessage().contains(QStringLiteral("Removed 1 missing track(s)")), 5000);
        QVERIFY(coreRuntime.flushWrites());
        QVERIFY(coreRuntime.drain());

        const Track afterA = core.database()->trackForPath(pathA);
        const Track afterB = core.database()->trackForPath(pathB);
        const Track afterC = core.database()->trackForPath(pathC);
        QCOMPARE(afterA.path, pathA);
        QVERIFY(!afterA.missing);
        QCOMPARE(afterB.path, pathB);
        QVERIFY(afterB.missing);
        QVERIFY(afterC.path.isEmpty());

        const QVector<PlaylistItem> itemsAfter1 = core.playlistDatabase()->items(playlistId);
        QCOMPARE(itemsAfter1.size(), 3);
        QCOMPARE(itemsAfter1.at(0).trackPath, pathA);
        QCOMPARE(itemsAfter1.at(0).status, PlaylistItemStatus::Matched);
        QCOMPARE(itemsAfter1.at(1).trackPath, pathB);
        QCOMPARE(itemsAfter1.at(1).status, PlaylistItemStatus::Matched);
        QCOMPARE(itemsAfter1.at(2).trackPath, pathC);
        QCOMPARE(itemsAfter1.at(2).status, PlaylistItemStatus::Missing);
        QCOMPARE(trackPaths(core.player()->queue()), (QStringList{pathA, pathB}));

        // 2. Capture {B} before confirmation; while the prompt is open, make B
        //    present and mark unconfirmed A missing. Zero rows are deleted, and
        //    neither playlists nor the queue may change.
        bool confirmedTwice = false;
        QTimer acceptSecond;
        acceptSecond.setInterval(10);
        QObject::connect(&acceptSecond, &QTimer::timeout, &window, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box || confirmedTwice) return;
            acceptSecond.stop();
            QVERIFY(core.database()->setTracksMissing({pathB}, false).has_value());
            QVERIFY(core.database()->setTracksMissing({pathA}, true).has_value());
            confirmedTwice = true;
            if (auto *yes = box->button(QMessageBox::Yes)) {
                yes->click();
            } else {
                box->done(QMessageBox::Yes);
            }
        });
        acceptSecond.start();

        window.removeMissingTracks();
        QTRY_VERIFY_WITH_TIMEOUT(confirmedTwice, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(
            window.statusBar()->currentMessage().contains(QStringLiteral("Removed 0 missing track(s)")), 5000);
        QVERIFY(coreRuntime.flushWrites());
        QVERIFY(coreRuntime.drain());

        QCOMPARE(core.database()->trackForPath(pathA).path, pathA);
        QVERIFY(core.database()->trackForPath(pathA).missing);
        QCOMPARE(core.database()->trackForPath(pathB).path, pathB);
        QVERIFY(!core.database()->trackForPath(pathB).missing);

        const QVector<PlaylistItem> itemsAfter2 = core.playlistDatabase()->items(playlistId);
        QCOMPARE(itemsAfter2.at(0).status, PlaylistItemStatus::Matched);
        QCOMPARE(itemsAfter2.at(1).status, PlaylistItemStatus::Matched);
        QCOMPARE(itemsAfter2.at(2).status, PlaylistItemStatus::Missing);
        QCOMPARE(trackPaths(core.player()->queue()), (QStringList{pathA, pathB}));
    }

    void singleTrackQueuesSkipAutoBacklogForRegularAndRadio()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        window.m_state->removeSetting(QStringLiteral("queue.snapshots"));

        Track one;
        one.path = QStringLiteral("/music/single-only.flac");
        one.title = QStringLiteral("Single Only");
        one.artistName = QStringLiteral("Artist");
        window.m_player->resetQueue({one}, 0);
        QVERIFY(coreRuntime.drain());
        window.markQueueAsSpontaneous(QStringLiteral("queue:single-regular"));
        QVERIFY(coreRuntime.drain());
        window.snapshotCurrentQueueAsPrevious();
        QVERIFY(coreRuntime.drain());

        window.markQueueAsSpontaneous(QStringLiteral("queue:single-radio"));
        QVERIFY(coreRuntime.drain());
        window.snapshotCurrentQueueAsPrevious(QStringLiteral("radio"));
        QVERIFY(coreRuntime.drain());

        QJsonObject root = window.loadQueueSnapshotsRoot();
        QCOMPARE(root.value(QStringLiteral("backlog")).toArray().size(), 0);
        QCOMPARE(root.value(QStringLiteral("radioBacklog")).toArray().size(), 0);

        Track two = one;
        two.path = QStringLiteral("/music/pair-second.flac");
        two.title = QStringLiteral("Pair Second");
        window.m_player->resetQueue({one, two}, 0);
        QVERIFY(coreRuntime.drain());
        window.markQueueAsSpontaneous(QStringLiteral("queue:pair-regular"));
        QVERIFY(coreRuntime.drain());
        window.snapshotCurrentQueueAsPrevious();
        QVERIFY(coreRuntime.drain());

        window.markQueueAsSpontaneous(QStringLiteral("queue:pair-radio"));
        QVERIFY(coreRuntime.drain());
        window.snapshotCurrentQueueAsPrevious(QStringLiteral("radio"));
        QVERIFY(coreRuntime.drain());

        root = window.loadQueueSnapshotsRoot();
        QCOMPARE(root.value(QStringLiteral("backlog")).toArray().size(), 1);
        QCOMPARE(root.value(QStringLiteral("radioBacklog")).toArray().size(), 1);
    }

    void tabBarOrderVisibilityAndNavigationShortcuts()
    {
        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        window.show();

        QVERIFY(window.m_navBar != nullptr);
        QCOMPARE(window.m_navBar->tabOrder(),
                 (QStringList{QStringLiteral("queue"), QStringLiteral("library"), QStringLiteral("playlists"),
                              QStringLiteral("search"), QStringLiteral("files"), QStringLiteral("history"),
                              QStringLiteral("extensions")}));
        QVERIFY(window.m_navBar->isVisible());

        // Hide and restore the tab bar through the Show tab bar toggle.
        window.applyTabBarVisible(false);
        QVERIFY(!window.m_navBar->isVisible());
        QCOMPARE(window.m_state->setting(QStringLiteral("ui.showTabBar")), QStringLiteral("false"));
        window.applyTabBarVisible(true);
        QVERIFY(window.m_navBar->isVisible());
        QCOMPARE(window.m_state->setting(QStringLiteral("ui.showTabBar")), QStringLiteral("true"));

        // Reordering and hiding tabs is purely visual and does not shift shortcuts.
        const QStringList customOrder{QStringLiteral("files"), QStringLiteral("search"), QStringLiteral("queue"),
                                      QStringLiteral("library"), QStringLiteral("playlists"), QStringLiteral("history"),
                                      QStringLiteral("extensions")};
        window.m_navBar->setTabConfig(customOrder, {QStringLiteral("history")});
        QCOMPARE(window.m_navBar->tabOrder(), customOrder);
        QVERIFY(window.m_navBar->hiddenTabs().contains(QStringLiteral("history")));

        // Default Navigation shortcuts stay bound to their views (3 = Playlists, 5 = Files).
        window.triggerNavigationAction(QString::fromLatin1(NavigationAction::OpenPlaylists));
        QCOMPARE(window.m_mainView, MainView::Playlist);
        window.triggerNavigationAction(QString::fromLatin1(NavigationAction::OpenFiles));
        QCOMPARE(window.m_mainView, MainView::LibraryFileExplorer);
        window.triggerNavigationAction(QString::fromLatin1(NavigationAction::OpenQueue));
        QCOMPARE(window.m_mainView, MainView::Queue);
    }

    void themeSwitchUpdatesPlaylistSidebarAndFaces()
    {
        const QPalette savedPalette = QApplication::palette();
        const auto restorePalette = qScopeGuard([&savedPalette]() {
            QApplication::setPalette(savedPalette);
        });

        auto makePalette = [&savedPalette](bool dark) {
            QPalette p = savedPalette;
            if (dark) {
                p.setColor(QPalette::Window, QColor(28, 30, 34));
                p.setColor(QPalette::Base, QColor(22, 24, 28));
                p.setColor(QPalette::AlternateBase, QColor(32, 35, 40));
                p.setColor(QPalette::Button, QColor(38, 41, 47));
                p.setColor(QPalette::Mid, QColor(68, 72, 80));
                p.setColor(QPalette::Text, QColor(235, 238, 242));
                p.setColor(QPalette::WindowText, QColor(235, 238, 242));
                p.setColor(QPalette::Highlight, QColor(62, 132, 224));
                p.setColor(QPalette::HighlightedText, QColor(255, 255, 255));
            } else {
                p.setColor(QPalette::Window, QColor(244, 245, 247));
                p.setColor(QPalette::Base, QColor(255, 255, 255));
                p.setColor(QPalette::AlternateBase, QColor(240, 242, 245));
                p.setColor(QPalette::Button, QColor(236, 238, 242));
                p.setColor(QPalette::Mid, QColor(196, 200, 208));
                p.setColor(QPalette::Text, QColor(24, 26, 30));
                p.setColor(QPalette::WindowText, QColor(24, 26, 30));
                p.setColor(QPalette::Highlight, QColor(42, 114, 214));
                p.setColor(QPalette::HighlightedText, QColor(255, 255, 255));
            }
            return p;
        };

        QApplication::setPalette(makePalette(true));

        NavigationFixture coreRuntime;
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        window.resize(1100, 720);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));

        // Instantiate all main faces so live theme switching exercises every one.
        window.switchMainView(MainView::Queue);
        window.switchMainView(MainView::LibraryFileExplorer);
        window.switchMainView(MainView::Search);
        window.switchMainView(MainView::Playlist);
        QCoreApplication::processEvents();

        auto *playlistView = window.m_playlistView;
        QVERIFY(playlistView != nullptr);
        auto *playlistList = playlistView->findChild<QListWidget *>(QStringLiteral("PlaylistList"));
        QVERIFY(playlistList != nullptr);
        QVERIFY(playlistList->styleSheet().contains(QStringLiteral("background: palette(base)")));
        const QString darkCss = playlistList->styleSheet();
        const QImage darkGrab = playlistList->viewport()->grab().toImage();
        QVERIFY(!darkGrab.isNull());
        const QColor darkBg = darkGrab.pixelColor(darkGrab.width() / 2, std::max(0, darkGrab.height() - 4));
        QVERIFY2(darkBg.lightness() < 100,
                 qPrintable(QStringLiteral("Expected dark playlist sidebar pixel, got %1").arg(darkBg.name())));

        // Switch live to light theme and deliver ThemeChange to MainWindow.
        QApplication::setPalette(makePalette(false));
        QEvent themeEvt(QEvent::ThemeChange);
        QApplication::sendEvent(&window, &themeEvt);
        QCoreApplication::processEvents();
        QTest::qWait(20);

        const QString lightCss = playlistList->styleSheet();
        QVERIFY(lightCss.contains(QStringLiteral("background: palette(base)")));
        QVERIFY(lightCss != darkCss);
        const QImage lightGrab = playlistList->viewport()->grab().toImage();
        QVERIFY(!lightGrab.isNull());
        const QColor lightBg = lightGrab.pixelColor(lightGrab.width() / 2, std::max(0, lightGrab.height() - 4));
        QVERIFY2(lightBg.lightness() > 180,
                 qPrintable(QStringLiteral("Expected light playlist sidebar pixel, got %1").arg(lightBg.name())));

        // Switch back to dark theme and confirm the sidebar flips back cleanly.
        QApplication::setPalette(makePalette(true));
        QEvent themeEvtBack(QEvent::ThemeChange);
        QApplication::sendEvent(&window, &themeEvtBack);
        QCoreApplication::processEvents();
        QTest::qWait(20);

        QCOMPARE(playlistList->styleSheet(), darkCss);
        const QImage darkAgainGrab = playlistList->viewport()->grab().toImage();
        const QColor darkAgainBg = darkAgainGrab.pixelColor(darkAgainGrab.width() / 2,
                                                            std::max(0, darkAgainGrab.height() - 4));
        QVERIFY2(darkAgainBg.lightness() < 100,
                 qPrintable(QStringLiteral("Expected dark playlist sidebar pixel after toggle back, got %1")
                                .arg(darkAgainBg.name())));
    }

    void sidebarQueueForwardsAddToPlaylist()
    {
        NavigationFixture coreRuntime([] { return new RuntimeTest::InertPlayback; });
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;

        Track track;
        track.path = m_stateRoot.filePath(QStringLiteral("sidebar-add.wav"));
        track.title = QStringLiteral("Sidebar Song");
        track.artistName = QStringLiteral("Sidebar Artist");
        QVERIFY(writeSilentWav(track.path));

        window.m_player->resetQueue({track}, 0);
        QVERIFY(coreRuntime.drain());

        QSignalSpy sidebarSpy(window.m_rightSidebar, &RightSidebar::addToPlaylistRequested);
        bool dialogOpened = false;
        QString dialogTitle;
        QTimer dismiss;
        connect(&dismiss, &QTimer::timeout, [&]() {
            if (auto *dlg = qobject_cast<QInputDialog *>(QApplication::activeModalWidget())) {
                dialogOpened = true;
                dialogTitle = dlg->windowTitle();
                dismiss.stop();
                dlg->reject();
            }
        });
        dismiss.start(5);

        auto *sidebarTable = window.m_rightSidebar->m_queueTable;
        QVERIFY(sidebarTable != nullptr);
        emit sidebarTable->addToPlaylistRequested(QVector<Track>{track});
        QTRY_VERIFY(dialogOpened);
        dismiss.stop();

        QCOMPARE(sidebarSpy.count(), 1);
        const auto forwarded = sidebarSpy.first().first().value<QVector<Track>>();
        QCOMPARE(forwarded.size(), 1);
        QCOMPARE(forwarded.first().path, track.path);
        QCOMPARE(dialogTitle, QStringLiteral("Add to playlist"));
    }

    void lazyQueueScreenReceivesRadioAndDiffState()
    {
        NavigationFixture coreRuntime([] { return new RuntimeTest::InertPlayback; });
        QVERIFY2(coreRuntime.start(), qPrintable(coreRuntime.startupError()));
        auto windowOwner = coreRuntime.makeWindow();
        MainWindow &window = *windowOwner;
        QVERIFY(window.m_queueScreen == nullptr);

        Track t1, t2, t3;
        t1.path = m_stateRoot.filePath(QStringLiteral("lazy-q-1.wav"));
        t2.path = m_stateRoot.filePath(QStringLiteral("lazy-q-2.wav"));
        t3.path = m_stateRoot.filePath(QStringLiteral("lazy-q-3.wav"));
        t1.title = QStringLiteral("One");
        t2.title = QStringLiteral("Two");
        t3.title = QStringLiteral("Three");
        QVERIFY(writeSilentWav(t1.path));
        QVERIFY(writeSilentWav(t2.path));
        QVERIFY(writeSilentWav(t3.path));

        // Establish playlist-backed queue with a live diff (+2 added) and active extension radio BEFORE QueueScreen exists.
        window.m_player->resetQueue({t1, t2, t3}, 0);
        window.m_queueSnapshotStore->setQueueIdentity(
            QStringLiteral("playlist:42"), QStringLiteral("playlist"), 42, QStringLiteral("Road Trip"), {});
        window.m_queueSnapshotStore->setBasePlaylistTracks({t1});
        QVERIFY(coreRuntime.drain());
        QVERIFY(window.queueIsPlaylistSourced());
        QCOMPARE(window.m_queueSnapshotStore->playlistDiffAdded(), 2);

        window.m_activeExtensionRadio = MainWindow::ActiveExtensionRadio{
            QStringLiteral("example.radio"),
            QStringLiteral("session-1"),
            QStringLiteral("Synth Mix"),
            QVector<ExtensionRadioChip>{
                {QStringLiteral("chip-all"), QStringLiteral("All"), true},
                {QStringLiteral("chip-chill"), QStringLiteral("Chill"), false},
            },
            QStringLiteral("cursor-next"),
            false,
        };

        QVERIFY(window.m_queueScreen == nullptr);
        window.switchMainView(MainView::Queue);
        QCoreApplication::processEvents();

        QVERIFY(window.m_queueScreen != nullptr);
        QVERIFY(!window.m_queueScreen->m_radioTunerBar->isHidden());
        QCOMPARE(window.m_queueScreen->m_radioTunerTitle->text(), QStringLiteral("Synth Mix:"));
        QCOMPARE(window.m_queueScreen->m_radioChipsLayout->count(), 2);
        QVERIFY(!window.m_queueScreen->m_radioMoreButton->isHidden());

        QVERIFY(!window.m_queueScreen->m_playlistDiffBar->isHidden());
        QVERIFY2(window.m_queueScreen->m_playlistDiffLabel->text().contains(QStringLiteral("Road Trip")),
                 qPrintable(window.m_queueScreen->m_playlistDiffLabel->text()));
        QVERIFY2(window.m_queueScreen->m_playlistDiffLabel->text().contains(QStringLiteral("+2")),
                 qPrintable(window.m_queueScreen->m_playlistDiffLabel->text()));
    }

    void updateBannerPreservesAccountAndRowsOnRefresh()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        const QString extDir = stateRoot.filePath(QStringLiteral("data/extensions"));
        QVERIFY(QDir().mkpath(extDir));
        const QString id = QStringLiteral("example.banner");
        const QString scriptPath = stateRoot.filePath(QStringLiteral("banner_fixture.py"));
        const QByteArray script = R"PY(#!/usr/bin/env python3
import json, sys
def emit(msg):
    sys.stdout.write(json.dumps({"v": 1, **msg}, separators=(",", ":")) + "\n")
    sys.stdout.flush()
for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    if msg.get("type") == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.banner", "version": "1.0"},
              "capabilities": msg["granted"]})
        emit({"type": "request", "id": 1, "method": "connections.open",
              "params": {"account": "acct-1", "name": "Synthetic"}, "deadline_ms": 4000})
)PY";
        QFile py(scriptPath);
        QVERIFY(py.open(QIODevice::WriteOnly));
        QCOMPARE(py.write(script), script.size());
        py.close();
        QVERIFY(QFile::setPermissions(scriptPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

        const auto writeManifest = [&](const QString &version) {
            QJsonObject manifest{
                {QStringLiteral("manifest_version"), 1},
                {QStringLiteral("id"), id},
                {QStringLiteral("name"), QStringLiteral("Banner Fixture")},
                {QStringLiteral("version"), version},
                {QStringLiteral("executable"), scriptPath},
                {QStringLiteral("protocol_versions"), QJsonArray{1}},
                {QStringLiteral("capabilities"), QJsonArray{QStringLiteral("connections")}},
            };
            QFile file(QDir(extDir).filePath(id + QStringLiteral(".extension.json")));
            if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
            const auto bytes = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
            return file.write(bytes) == bytes.size();
        };

        // 1. Enable and connect v1.0 so a migratable connection exists on disk.
        QVERIFY(writeManifest(QStringLiteral("1.0")));
        const QString oldRoot = qEnvironmentVariable("MUZAITEN_STATE_ROOT");
        qputenv("MUZAITEN_STATE_ROOT", stateRoot.path().toUtf8());
        const QScopeGuard restoreEnv([oldRoot] {
            if (oldRoot.isEmpty()) qunsetenv("MUZAITEN_STATE_ROOT");
            else qputenv("MUZAITEN_STATE_ROOT", oldRoot.toUtf8());
        });
        {
            NavigationFixture initial([] { return new RuntimeTest::InertPlayback; });
            QVERIFY2(initial.start(), qPrintable(initial.startupError()));
            AppCore &core = initial.core();
            QTRY_VERIFY(core.extensionHost()->handleIpc(QStringLiteral("extensions-status"), {})
                .value(QStringLiteral("storage_ready")).toBool());
            QVERIFY(core.extensionHost()->setEnabled(id, true));
            QVERIFY(core.extensionHost()->handleIpc(QStringLiteral("extensions-connect"), {{QStringLiteral("id"), id}})
                .value(QStringLiteral("ok")).toBool());
            QTRY_VERIFY([&] {
                for (const auto &ext : core.extensionHost()->extensions()) {
                    if (ext.id != id) continue;
                    for (const auto &conn : ext.connections)
                        if (!conn.retired && conn.connected) return true;
                }
                return false;
            }());
        }

        // 2. Replace manifest with v1.1 so the next launch detects an update with a migratable session.
        QVERIFY(writeManifest(QStringLiteral("1.1")));
        {
            NavigationFixture updated([] { return new RuntimeTest::InertPlayback; });
            QVERIFY2(updated.start(), qPrintable(updated.startupError()));
            AppCore &core = updated.core();
            QTRY_VERIFY(core.extensionHost()->handleIpc(QStringLiteral("extensions-status"), {})
                .value(QStringLiteral("storage_ready")).toBool());

            auto windowOwner = updated.makeWindow();
            ExtensionsDialog dialog(updated.client(), windowOwner.get());
            QTRY_VERIFY(!dialog.m_updateBanner->isHidden() && dialog.m_table->rowCount() == 1);
            QCOMPARE(dialog.m_updateBtn->text(), QStringLiteral("&Update and keep session"));

            auto *item0 = dialog.m_table->item(0, 0);
            auto *item1 = dialog.m_table->item(0, 1);
            auto *item2 = dialog.m_table->item(0, 2);
            QVERIFY(item0 && item1 && item2);

            const quint64 revBefore = dialog.m_revision;
            dialog.refresh();
            QTRY_VERIFY(dialog.m_revision > revBefore && !dialog.m_refreshPending);

            QCOMPARE(dialog.m_updateBtn->text(), QStringLiteral("&Update and keep session"));
            QCOMPARE(dialog.m_table->item(0, 0), item0);
            QCOMPARE(dialog.m_table->item(0, 1), item1);
            QCOMPARE(dialog.m_table->item(0, 2), item2);
            QVERIFY(dialog.m_detailVersion->text().contains(QStringLiteral("Unverified")));
            QVERIFY(dialog.m_detailVersion->text().contains(QStringLiteral("Locally managed")));
            QVERIFY(!dialog.m_autoUpdate->isEnabled());
            QVERIFY(!dialog.m_autoUpdate->isChecked());
            QVERIFY(!dialog.m_onlineChecks->isChecked());
            dialog.m_onlineChecks->click();
            QTRY_VERIFY(dialog.m_onlineChecks->isEnabled() && core.extensionHost()->onlineReleaseChecks());
            dialog.m_onlineChecks->click();
            QTRY_VERIFY(dialog.m_onlineChecks->isEnabled() && !core.extensionHost()->onlineReleaseChecks());

            dialog.m_extensions[0].autoUpdateEligible = true;
            dialog.m_extensions[0].autoUpdate = true;
            dialog.m_extensions[0].failedVersion = QStringLiteral("2");
            dialog.m_extensions[0].rollbackReason = QStringLiteral("handshake_failed");
            dialog.m_extensions[0].remoteVersion = QStringLiteral("3");
            dialog.m_extensions[0].releaseHold = QStringLiteral("Update Muzaiten to ≥ 9999 first");
            dialog.m_extensions[0].hasMigratableSession = false;
            dialog.updateInspector();
            QVERIFY(!dialog.m_updateBanner->isHidden());
            QCOMPARE(dialog.m_updateBtn->text(), QStringLiteral("&Approve update"));
            QVERIFY(dialog.m_autoUpdate->isChecked() && dialog.m_autoUpdate->isEnabled());
            QVERIFY(dialog.m_detailVersion->text().contains(QStringLiteral("Rolled back 2 (handshake_failed)")));
            QVERIFY(dialog.m_detailVersion->text().contains(QStringLiteral("Update available: 3")));
            QVERIFY(dialog.m_detailVersion->text().contains(QStringLiteral("Update Muzaiten to ≥ 9999 first")));

            dialog.m_extensions[0].hasMigratableSession = true;
            dialog.updateInspector();
            QVERIFY(!dialog.m_updateBanner->isHidden());
            QCOMPARE(dialog.m_updateBtn->text(), QStringLiteral("&Update and keep session"));

            dialog.m_extensions[0].updateAvailable = false;
            dialog.updateInspector();
            QVERIFY(dialog.m_updateBanner->isHidden());

            dialog.m_extensions[0].updateAvailable = true;
            dialog.updateInspector();
            QVERIFY(!dialog.m_updateBanner->isHidden());
            QCOMPARE(dialog.m_updateBtn->text(), QStringLiteral("&Update and keep session"));
        }
    }

private:
    QTemporaryDir m_stateRoot{navigationStateTemplate()};
};

QTEST_MAIN(MainWindowNavigationTest)
#include "test_main_window_navigation.moc"
