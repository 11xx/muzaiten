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
#include "ui/PanelSearchController.h"
#include "ui/PlaylistView.h"
#include "ui/QueueSnapshotStore.h"
#include "ui/QueueStore.h"
#include "ui/QueueScreen.h"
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
#include "ui/RightSidebar.h"
#undef private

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
#include <QDialogButtonBox>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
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

PlaybackProfile directProfile(const QString &stableId, const QString &hw)
{
    PlaybackProfile profile;
    profile.mode = QStringLiteral("bit-perfect");
    profile.sink = QStringLiteral("alsa");
    profile.device = hw;
    profile.deviceId = stableId;
    profile.deviceLabel = QStringLiteral("Card A");
    profile.softwareVolume = false;
    profile.releaseSinkOnPause = true;
    return profile;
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

QJsonObject storedJsonObject(const SettingsStore &store, const QString &key)
{
    return QJsonDocument::fromJson(store.setting(key).toUtf8()).object();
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

QString navigationStateTemplate()
{
    const QString evidenceRoot = qEnvironmentVariable("MUZAITEN_TEST_EVIDENCE_DIR");
    return QDir(evidenceRoot.isEmpty() ? QDir::tempPath() : evidenceRoot)
        .filePath(QStringLiteral("navigation-XXXXXX"));
}

bool writeFixtureFile(const QString &path, const QByteArray &bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size();
}

QJsonObject readFixtureObject(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject{};
}

QJsonObject semanticStatusFixture(bool audioOnly = true, bool conversion = false)
{
    QJsonObject model{
        {QStringLiteral("source"), QStringLiteral("https://example.org/model")},
        {QStringLiteral("license"), QStringLiteral("CC0-1.0")},
        {QStringLiteral("approximate_bytes"), 790'000'000},
        {QStringLiteral("converted_approximate_bytes"), conversion ? 900'000'000 : 790'000'000},
        {QStringLiteral("cache_path"), QStringLiteral("/isolated/model-cache")},
        {QStringLiteral("sha256"), QString(64, QLatin1Char('a'))},
    };
    if (audioOnly) model.insert(QStringLiteral("audio_component_approximate_bytes"), 285'000'000);
    return {{QStringLiteral("state"), QStringLiteral("provider-ready")},
            {QStringLiteral("provider_path"), QStringLiteral("/isolated/provider")},
            {QStringLiteral("provider_source"), QStringLiteral("saved")},
            {QStringLiteral("provider"), QJsonObject{{QStringLiteral("model"), model}}}};
}

class DelayedSemanticStatusFixture final {
public:
    DelayedSemanticStatusFixture()
        : root(QDir(qEnvironmentVariable("MUZAITEN_STATE_ROOT")).filePath(QStringLiteral("semantic-helper")))
        , binary(QDir(root).filePath(QStringLiteral("muzaiten-features")))
        , savedPath(qgetenv("PATH"))
    {
    }

    ~DelayedSemanticStatusFixture() { qputenv("PATH", savedPath); }

    bool install()
    {
        if (!QDir().mkpath(root)) return false;
        const QByteArray script = R"PY(#!/usr/bin/env python3
import json
import pathlib
import sys
import time

root = pathlib.Path(__file__).resolve().parent
args = sys.argv[1:]

def record_json(path, value):
    temporary = path.with_suffix(".tmp")
    temporary.write_text(json.dumps(value))
    temporary.replace(path)

if args[0] == "status":
    request = json.loads((root / "request.json").read_text())
    gate = root / request["id"]
    gate.mkdir(exist_ok=True)
    record_json(gate / "started.json", {"args": args})
    while not (gate / "release").exists():
        time.sleep(0.01)
    print(request["stdout"], flush=True)
    sys.exit(request["exit_code"])
if args[:2] == ["model", "download"]:
    record_json(root / "download.json", {"args": args})
    print(json.dumps({"event": "progress", "completed": 1, "total": 1}), flush=True)
    sys.exit(0)
sys.exit(2)
)PY";
        if (!writeFixtureFile(binary, script)
            || !QFile::setPermissions(binary, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)) return false;
        qputenv("PATH", root.toUtf8() + ':' + savedPath);
        return prepare(QStringLiteral("first"));
    }

    bool prepare(const QString &id, const QJsonObject &semantic = semanticStatusFixture(),
                 int exitCode = 0, bool malformed = false)
    {
        const QString output = malformed ? QStringLiteral("invalid JSON")
            : QString::fromUtf8(QJsonDocument(QJsonObject{{QStringLiteral("semantic"), semantic}})
                                    .toJson(QJsonDocument::Compact));
        return writeFixtureFile(QDir(root).filePath(QStringLiteral("request.json")),
            QJsonDocument(QJsonObject{{QStringLiteral("id"), id}, {QStringLiteral("stdout"), output},
                                      {QStringLiteral("exit_code"), exitCode}}).toJson());
    }

    QString startedPath(const QString &id = QStringLiteral("first")) const
    {
        return QDir(root).filePath(id + QStringLiteral("/started.json"));
    }

    bool release(const QString &id = QStringLiteral("first")) const
    {
        return QDir().mkpath(QDir(root).filePath(id))
            && writeFixtureFile(QDir(root).filePath(id + QStringLiteral("/release")), {});
    }

    QString downloadPath() const { return QDir(root).filePath(QStringLiteral("download.json")); }

    const QString root;
    const QString binary;
    const QByteArray savedPath;
};

QAbstractButton *messageButton(QMessageBox *box, const QString &text)
{
    for (QAbstractButton *button : box->buttons()) {
        if (button->text() == text) return button;
    }
    return nullptr;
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
        QVERIFY(!hidden->isHidden());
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
            AppCore fixture;
            fixture.player()->resetQueue(saved);
            fixture.queueSession()->saveQueueState();
        }
        AppCore core;
        QSignalSpy resets(core.player(), &PlayerCore::queueReset);
        QJsonObject enqueueReply;
        QJsonObject raiseReply;
        WindowConstructionProbe probe;
        probe.onConstruction = [&]() {
            QVERIFY(core.window() == nullptr);
            enqueueReply = ipcRequest(core, QStringLiteral("enqueue"),
                {{QStringLiteral("paths"), paths}, {QStringLiteral("play"), true}});
            emit core.mpris()->raiseRequested();
            raiseReply = ipcRequest(core, QStringLiteral("raise"));
            // Deliver the queued IPC Raise while the outer constructor owns creation.
            QCoreApplication::sendPostedEvents(&core, QEvent::MetaCall);
        };
        qApp->installEventFilter(&probe);
        const auto removeProbe = qScopeGuard([&]() { qApp->removeEventFilter(&probe); });
        core.showWindow();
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
        QCOMPARE(core.window()->m_queueStore->tracks().size(), expected.size());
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
            AppCore fixture;
            fixture.player()->resetQueue(tracks, 0, 2);
            fixture.player()->setRepeatMode(RepeatMode::All);
            fixture.queueSession()->saveQueueState();
            QVERIFY(fixture.settings()->setSetting(QStringLiteral("playback.state"),
                QString::fromUtf8(QJsonDocument(QJsonObject{{QStringLiteral("queueIndex"), 0},
                    {QStringLiteral("trackPath"), tracks.first().path},
                    {QStringLiteral("positionMs"), QStringLiteral("0")},
                    {QStringLiteral("state"), QStringLiteral("paused")}}).toJson(QJsonDocument::Compact))));
        }
        AppCore core;
        QVERIFY(core.window() == nullptr);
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
        QVERIFY(core.window() == nullptr);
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
            AppCore core;
            core.player()->resetQueue(tracks.mid(0, 2), 0);
            core.queueSession()->setQueueIdentity(QStringLiteral("queue:playlist"), QStringLiteral("playlist"),
                                                  core.playlistDatabase()->createPlaylist(QStringLiteral("Source")),
                                                  QStringLiteral("Source"));
            identity = core.queueSession()->queueId();
            core.showWindow();
            QVERIFY(core.window()->queueIsPlaylistSourced());
            core.releaseWindow();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            QVERIFY(core.window() == nullptr);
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
            core.showWindow();
            QCOMPARE(trackPaths(core.player()->queue()), expected);
            QCOMPARE(core.player()->queueIndex(), index);
            QCOMPARE(core.player()->playNextInsertIndex(), boundary);
            QCOMPARE(core.player()->shuffleMode(), ShuffleMode::Queue);
            QCOMPARE(core.queueSession()->queueId(), identity);
            QVERIFY(core.window()->queueIsPlaylistSourced());
            QCOMPARE(core.window()->m_playerBar->m_shuffleMode, ShuffleMode::Queue);
            QCOMPARE(core.window()->m_queueStore->currentIndex(), index);
            QCOMPARE(resets.count(), 0);
            core.releaseWindow();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            core.player()->appendTracks({tracks.first()});
            // Destruction must flush a pending headless save as well.
            core.player()->stop();
        }
        AppCore restored;
        QVERIFY(restored.window() == nullptr);
        QCOMPARE(restored.player()->queue().size(), 4);
        QCOMPARE(restored.queueSession()->queueId(), identity);
        QCOMPARE(restored.player()->shuffleMode(), ShuffleMode::Queue);
        QCOMPARE(restored.player()->queueIndex(), 1);
        QCOMPARE(restored.player()->playNextInsertIndex(), 2);
    }

    void normalSearchReopenRefreshesRetaggedRows()
    {
        AppCore core;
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
            MainWindow window(&core);
            window.switchMainView(MainView::Search);
            QTRY_COMPARE(Search::IndexCache::read(cache).records.value(0).title, QStringLiteral("Original"));
        }
        track.title = QStringLiteral("Retagged");
        QVERIFY(core.database()->upsertTrack(track));
        {
            Search::SearchWorker worker(core.databasePath());
            worker.rebuildIndex();
            worker.clearIndex();
            QCoreApplication::processEvents();
            QCOMPARE(Search::IndexCache::read(cache).records.value(0).title, QStringLiteral("Original"));
        }
        MainWindow reopened(&core);
        reopened.switchMainView(MainView::Search);
        QTRY_COMPARE(Search::IndexCache::read(cache).records.value(0).title, QStringLiteral("Retagged"));
    }

    void searchSubmissionCoalescesObsoleteQueries()
    {
        Search::SearchWorker worker(QStringLiteral("unused"));
        QSignalSpy results(&worker, &Search::SearchWorker::resultsReady);
        worker.submitQuery(1, QStringLiteral("first"), false);
        worker.submitQuery(2, QString(), false);
        QTRY_COMPARE(results.count(), 1);
        QCOMPARE(results.first().first().toULongLong(), quint64(2));
    }

    void forcedSearchRefreshReadsChangedRowsWithSameSignature()
    {
        AppCore core;
        Track track;
        track.path = QStringLiteral("/review/example.flac");
        track.parentDir = QStringLiteral("/review");
        track.filename = QStringLiteral("example.flac");
        track.title = QStringLiteral("Original");
        track.artistName = track.albumArtistName = QStringLiteral("Artist");
        track.albumTitle = QStringLiteral("Album");
        QVERIFY(core.database()->upsertTrack(track));
        MainWindow window(&core);
        window.switchMainView(MainView::Search);
        const QString cache = Search::IndexCache::defaultPath();
        QTRY_COMPARE(Search::IndexCache::read(cache).records.value(0).title, QStringLiteral("Original"));
        track.title = QStringLiteral("Changed");
        QVERIFY(core.database()->upsertTrack(track));
        window.m_searchView->forceRefresh();
        QTRY_COMPARE(Search::IndexCache::read(cache).records.value(0).title, QStringLiteral("Changed"));
    }

    void scanAbortsWhenFingerprintReadFails_data()
    {
        QTest::addColumn<bool>("lateFetch");
        QTest::newRow("prepare-error") << false;
        QTest::newRow("late-fetch-error") << true;
    }

    void scanAbortsWhenFingerprintReadFails()
    {
        QFETCH(bool, lateFetch);
        QTemporaryDir music;
        QVERIFY(music.isValid());
        const QString rootA = QDir(music.path()).filePath(QStringLiteral("a"));
        const QString rootB = QDir(music.path()).filePath(QStringLiteral("b"));
        for (const QString &root : {rootA, rootB}) {
            QVERIFY(QDir().mkpath(root));
            QVERIFY(writeSilentWav(QDir(root).filePath(QStringLiteral("new.wav"))));
        }
        AppCore core;
        Database *database = core.database();
        // A scanned track whose file is gone: only a successful read can mark it missing.
        Track gone;
        gone.path = QDir(rootA).filePath(QStringLiteral("gone.wav"));
        gone.parentDir = rootA;
        gone.filename = QStringLiteral("gone.wav");
        gone.title = QStringLiteral("Gone");
        gone.fileSize = 1;
        gone.fileMtime = 1;
        QVERIFY2(database->upsertTrack(gone), qPrintable(database->lastError()));
        QStringList gonePaths{gone.path};
        if (lateFetch) {
            Track late = gone;
            late.filename = QStringLiteral("late.wav");
            late.path = QDir(rootA).filePath(late.filename);
            QVERIFY2(database->upsertTrack(late), qPrintable(database->lastError()));
            gonePaths.append(late.path);
        }
        for (const QString &root : {rootA, rootB}) {
            ScanRoot scanRoot;
            scanRoot.name = QFileInfo(root).fileName();
            scanRoot.path = root;
            QVERIFY2(database->saveScanRoot(scanRoot), qPrintable(database->lastError()));
        }
        QCOMPARE(database->enabledScanRoots().size(), 2);

        const QString fixtureConnection = QStringLiteral("fingerprint-fault-%1")
                                              .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        const auto removeFixture = qScopeGuard([&fixtureConnection] { QSqlDatabase::removeDatabase(fixtureConnection); });
        {
            QSqlDatabase fixture = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), fixtureConnection);
            fixture.setDatabaseName(core.databasePath());
            QVERIFY(fixture.open());
            QSqlQuery query(fixture);
            if (!lateFetch) {
                // Only the fingerprint SELECT reads this column before the scan pipeline starts.
                QVERIFY(query.exec(QStringLiteral("ALTER TABLE tracks RENAME COLUMN metadata_scanned TO metadata_scanned_fault")));
                QVERIFY(!query.exec(QStringLiteral("SELECT path, file_mtime, file_size, metadata_scanned FROM tracks")));
            }
            QVERIFY(query.exec(QStringLiteral("SELECT COUNT(*) FROM tracks")) && query.next());
            QCOMPARE(query.value(0).toInt(), gonePaths.size());
        }
        const auto countTracks = [&fixtureConnection](const QString &where) {
            QSqlQuery query(QSqlDatabase::database(fixtureConnection));
            return query.exec(QStringLiteral("SELECT COUNT(*) FROM tracks WHERE ") + where) && query.next()
                ? query.value(0).toInt() : -1;
        };

        MainWindow window(&core);
        QSqlDatabase mainConnection;
        QString expectedError = QStringLiteral("metadata_scanned");
        if (lateFetch) {
            for (const QString &name : QSqlDatabase::connectionNames()) {
                if (name.startsWith(QLatin1String("main-"))) {
                    const auto connection = QSqlDatabase::database(name);
                    if (connection.databaseName() == core.databasePath()) mainConnection = connection;
                }
            }
            QVERIFY(mainConnection.isValid());
            const QString fixtureError = FingerprintCursorFixture::install(mainConnection);
            QVERIFY2(fixtureError.isEmpty(), qPrintable(fixtureError));
            QSqlQuery query(mainConnection);
            QVERIFY(query.exec(QStringLiteral("SELECT COUNT(*) FROM tracks")) && query.next());
            QCOMPARE(query.value(0).toInt(), gonePaths.size());
            QVERIFY(query.prepare(QStringLiteral(
                "SELECT path, file_mtime, file_size, metadata_scanned FROM tracks WHERE path = ? OR path LIKE ? ESCAPE '\\'")));
            query.addBindValue(rootA);
            query.addBindValue(rootA + QStringLiteral("/%"));
            QVERIFY(query.exec());
            QVERIFY(!query.lastError().isValid());
            QVERIFY(query.next());
            QCOMPARE(query.value(0).toString(), gone.path);
            QVERIFY(!query.lastError().isValid());
            QVERIFY(!query.next());
            QVERIFY(query.lastError().isValid());
            QCOMPARE(query.lastError().databaseText(), QStringLiteral("integer overflow"));
            expectedError = query.lastError().text();
        }
        QStringList messages;
        connect(window.statusBar(), &QStatusBar::messageChanged, &window, [&messages](const QString &message) {
            if (!message.isEmpty()) messages.append(message);
        });
        QStringList dialogs;
        QTimer dismiss;
        connect(&dismiss, &QTimer::timeout, &window, [&dialogs] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                dialogs.append(box->text());
                box->reject();
            }
        });
        dismiss.start(10);

        window.scanSourceRoots(database->enabledScanRoots());
        const bool started = window.m_scanThread != nullptr;
        if (started) {
            window.cancelScan();
            QTRY_VERIFY_WITH_TIMEOUT(window.m_scanThread == nullptr, 10000);
        }
        QVERIFY2(!started, "A failed fingerprint read must not start the scan pipeline");
        QVERIFY(window.m_scanPipeline == nullptr);
        QVERIFY(window.m_pendingScanRoots.isEmpty());
        QVERIFY(!window.m_ingestSessionActive);
        QVERIFY(window.m_activeScanRootPath.isEmpty());
        QVERIFY(window.m_scanProgress->isHidden());
        QVERIFY(window.m_stopScanButton->isHidden());
        QVERIFY(dialogs.isEmpty());
        const QStringList failures = messages.filter(QStringLiteral("Scan aborted"));
        QCOMPARE(failures.size(), 1);
        QVERIFY(failures.first().contains(rootA));
        QVERIFY2(failures.first().contains(expectedError), qPrintable(failures.first()));
        QCOMPARE(window.statusBar()->currentMessage(), failures.first());
        QCOMPARE(countTracks(QStringLiteral("1")), gonePaths.size());
        QCOMPARE(countTracks(QStringLiteral("COALESCE(missing, 0) <> 0")), 0);
        const QVector<ScanRoot> afterFailure = database->scanRoots();
        QCOMPARE(afterFailure.size(), 2);
        QCOMPARE(afterFailure.at(0).path, rootA);
        QCOMPARE(afterFailure.at(0).lastError, failures.first());
        QVERIFY(afterFailure.at(1).lastScannedAt.isEmpty());

        {
            QSqlQuery query(lateFetch ? mainConnection : QSqlDatabase::database(fixtureConnection));
            QVERIFY(query.exec(lateFetch ? QStringLiteral("DROP VIEW temp.tracks")
                                        : QStringLiteral("ALTER TABLE tracks RENAME COLUMN metadata_scanned_fault TO metadata_scanned")));
        }
        messages.clear();
        window.scanSourceRoots(database->enabledScanRoots());
        QVERIFY(window.m_scanThread != nullptr);
        QCOMPARE(window.m_activeScanRootPath, rootA);
        QTRY_VERIFY_WITH_TIMEOUT(window.m_scanThread == nullptr && window.m_pendingScanRoots.isEmpty()
                                 && window.m_fillThread == nullptr, 20000);
        QVERIFY(dialogs.isEmpty());
        QVERIFY(messages.filter(QStringLiteral("Scan aborted")).isEmpty());
        const qsizetype firstDone = messages.indexOf(QStringLiteral("Source scan complete: %1").arg(rootA));
        QVERIFY(firstDone >= 0);
        QVERIFY(messages.lastIndexOf(QStringLiteral("Source scans complete")) > firstDone);
        QCOMPARE(database->missingTrackPaths(), gonePaths);
        QCOMPARE(countTracks(QStringLiteral("path LIKE '%/new.wav'")), 2);
        for (const ScanRoot &root : database->scanRoots()) {
            QVERIFY(root.lastError.isEmpty());
            QVERIFY(!root.lastScannedAt.isEmpty());
        }
    }

    void coreOwnsItsWindowUntilDestruction()
    {
        QPointer<MainWindow> window;
        {
            AppCore core;
            core.showWindow();
            window = core.window();
            QVERIFY(!window.isNull());
        }
        QVERIFY2(window.isNull(), "The window must not outlive the stores owned by AppCore");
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

    void semanticStatusDescendants_data()
    {
        QTest::addColumn<QString>("action");
        for (const char *action : {"setup-cancel", "download-cancel", "timeout-setup",
                                  "timeout-download", "destroy", "close", "provider-path",
                                  "features-path", "replacement", "starting-cancel"}) {
            QTest::newRow(action) << QString::fromLatin1(action);
        }
    }

    void semanticStatusDescendants()
    {
#ifndef Q_OS_LINUX
        QSKIP("Descendant wait-status evidence requires Linux child-subreaper support");
#else
        QFETCH(QString, action);
        // A unique root per invocation: install() copies the helper binary and
        // reads provider.json, so reusing a root would fail the second data row
        // or trust a previous row's recorded PIDs.
        SemanticDescendantFixture fixture(QDir(qEnvironmentVariable("MUZAITEN_STATE_ROOT"))
                                              .filePath(QStringLiteral("descendants-%1").arg(
                                                  QUuid::createUuid().toString(QUuid::WithoutBraces))));
        QVERIFY(fixture.install());
        const QByteArray savedStartLatch = qgetenv("MUZAITEN_SEMANTIC_FIXTURE_START_LATCH");
        const auto restoreStartLatch = qScopeGuard([&]() {
            if (savedStartLatch.isNull()) qunsetenv("MUZAITEN_SEMANTIC_FIXTURE_START_LATCH");
            else qputenv("MUZAITEN_SEMANTIC_FIXTURE_START_LATCH", savedStartLatch);
        });
        if (action == QLatin1String("starting-cancel")) qputenv("MUZAITEN_SEMANTIC_FIXTURE_START_LATCH", "1");
        const QVariant savedDataDir = qApp->property("muzaiten.dataDir");
        const auto restoreDataDir = qScopeGuard([&]() { qApp->setProperty("muzaiten.dataDir", savedDataDir); });
        std::unique_ptr<SemanticDescendantFixture> replacement;
        AppCore core;
        auto window = std::make_unique<MainWindow>(&core);
        const bool forDownload = action != QLatin1String("setup-cancel")
            && action != QLatin1String("timeout-setup");
        if (forDownload) window->downloadSemanticModel();
        else window->configureSemanticProvider();
        QPointer<QProcess> helper = window->m_semanticStatusProcess;
        QVERIFY(helper != nullptr);
        const quint64 generation = window->m_semanticStatusGeneration;
        if (action == QLatin1String("starting-cancel")) {
            QCOMPARE(helper->state(), QProcess::Starting);
            window->cancelSemanticStatusRequest();
            QTRY_VERIFY_WITH_TIMEOUT(helper.isNull(), 2'000);
            QVERIFY(!fixture.ready());
            QVERIFY(fixture.sentinelAlive());
            QVERIFY(fixture.recordResult(0, true, true));
            return;
        }
        QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 2'000);
        QTRY_VERIFY_WITH_TIMEOUT(!fixture.read(QStringLiteral("sentinel")).isEmpty(), 2'000);
        QCOMPARE(fixture.read(QStringLiteral("provider")).value(QStringLiteral("ppid")).toInteger(),
                 fixture.read(QStringLiteral("helper")).value(QStringLiteral("pid")).toInteger());
        const qint64 helperPid =
            fixture.read(QStringLiteral("helper")).value(QStringLiteral("pid")).toInteger();
        QCOMPARE(fixture.read(QStringLiteral("helper")).value(QStringLiteral("pgid")).toInteger(), helperPid);
        QCOMPARE(fixture.read(QStringLiteral("provider")).value(QStringLiteral("pgid")).toInteger(), helperPid);
        QVERIFY(fixture.read(QStringLiteral("sentinel")).value(QStringLiteral("pgid")).toInteger() != helperPid);
        QVERIFY(!fixture.providerExited());
        QVERIFY(fixture.sentinelAlive());
        bool heartbeat = false;
        QTimer heartbeatContext;
        QTimer::singleShot(0, &heartbeatContext, [&]() { heartbeat = true; });
        QElapsedTimer elapsed;
        elapsed.start();
        if (action.startsWith(QLatin1String("timeout-"))) {
            QCOMPARE(window->m_semanticStatusTimeout->interval(), 45'000);
            window->m_semanticStatusTimeout->start(1);
        } else if (action == QLatin1String("destroy")) {
            window.reset();
        } else if (action == QLatin1String("close")) {
            window->close();
        } else if (action == QLatin1String("provider-path")) {
            QVERIFY(core.settings()->setSetting(QStringLiteral("analysis.semantic.providerPath"),
                                                QStringLiteral("/isolated/changed-provider")));
        } else if (action == QLatin1String("features-path")) {
            qApp->setProperty("muzaiten.dataDir", fixture.root.filePath(QStringLiteral("other-data")));
        } else if (action == QLatin1String("replacement")) {
            replacement = std::make_unique<SemanticDescendantFixture>(fixture.root.filePath(QStringLiteral("replacement")));
            QVERIFY(replacement->install());
            window->configureSemanticProvider();
        } else {
            window->m_semanticStatusDialog->findChild<QDialogButtonBox *>()
                ->button(QDialogButtonBox::Cancel)->click();
        }
        const qint64 actionMs = elapsed.elapsed();
        while (elapsed.elapsed() < 1'500
               && (!heartbeat || !helper.isNull() || !fixture.providerExited())) QTest::qWait(10);
        const bool providerExited = fixture.providerExited();
        QVERIFY(fixture.recordResult(elapsed.elapsed(), helper.isNull(), heartbeat, actionMs));
        qInfo("Descendant cancellation %s: helper=%lld provider=%lld sentinel=%lld action=%lldms exit=%lldms reaped=%d status=%d",
              qPrintable(action),
              fixture.read(QStringLiteral("helper")).value(QStringLiteral("pid")).toInteger(),
              fixture.read(QStringLiteral("provider")).value(QStringLiteral("pid")).toInteger(),
              fixture.read(QStringLiteral("sentinel")).value(QStringLiteral("pid")).toInteger(),
              actionMs, elapsed.elapsed(), int(providerExited), fixture.providerWaitStatus);
        QVERIFY(heartbeat);
        if (action != QLatin1String("replacement")) {
            QVERIFY2(actionMs < 500, "Cancellation must return without waiting on the provider");
        }
        QVERIFY(helper.isNull());
        QVERIFY2(providerExited, "The provider grandchild must exit and be reaped within 1500 ms");
        QVERIFY(WIFSIGNALED(fixture.providerWaitStatus));
        QCOMPARE(WTERMSIG(fixture.providerWaitStatus), SIGKILL);
        QVERIFY(fixture.sentinelAlive());
        QVERIFY(!QFile::exists(fixture.root.filePath(QStringLiteral("provider-release"))));
        QVERIFY(!QFile::exists(fixture.root.filePath(QStringLiteral("download.json"))));
        if (window != nullptr && !action.startsWith(QLatin1String("timeout-"))) {
            QVERIFY(window->m_semanticStatusGeneration != generation);
        }
        if (replacement != nullptr) {
            QTRY_VERIFY_WITH_TIMEOUT(replacement->ready(), 2'000);
            const qint64 replacementHelperPid =
                replacement->read(QStringLiteral("helper")).value(QStringLiteral("pid")).toInteger();
            QCOMPARE(replacement->read(QStringLiteral("helper")).value(QStringLiteral("pgid")).toInteger(),
                     replacementHelperPid);
            QCOMPARE(replacement->read(QStringLiteral("provider")).value(QStringLiteral("pgid")).toInteger(),
                     replacementHelperPid);
            QVERIFY(!replacement->providerExited());
            QVERIFY(replacement->sentinelAlive());
            QPointer<QProcess> newHelper = window->m_semanticStatusProcess;
            QVERIFY(newHelper != nullptr);
            window->finishSemanticStatusRequest(generation, true, semanticStatusFixture(), {});
            QCOMPARE(window->m_semanticStatusProcess, newHelper);
            window->cancelSemanticStatusRequest();
            QTRY_VERIFY_WITH_TIMEOUT(newHelper.isNull(), 1'500);
            QTRY_VERIFY_WITH_TIMEOUT(replacement->providerExited(), 1'500);
            QVERIFY(replacement->sentinelAlive());
        }
#endif
    }

    void semanticStatusHeartbeat_data()
    {
        QTest::addColumn<bool>("forDownload");
        QTest::newRow("setup") << false;
        QTest::newRow("download") << true;
    }

    void semanticStatusHeartbeat()
    {
        QFETCH(bool, forDownload);
        DelayedSemanticStatusFixture fixture;
        QVERIFY(fixture.install());
        AppCore core;
        MainWindow window(&core);
        QCOMPARE(window.resolveMuzaitenIndexBinary(), fixture.binary);
        bool heartbeat = false;
        QTimer::singleShot(0, &window, [&]() { heartbeat = true; });
        if (forDownload) window.downloadSemanticModel();
        else window.configureSemanticProvider();
        QVERIFY(window.m_semanticStatusProcess != nullptr);
        QCOMPARE(window.m_semanticStatusTimeout->interval(), 45'000);
        auto *waiting = window.m_semanticStatusDialog.data();
        QVERIFY(waiting != nullptr && waiting->isVisible());
        QCOMPARE(waiting->objectName(), QStringLiteral("semantic.status.waiting"));
        QVERIFY(waiting->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Cancel) != nullptr);
        QTRY_VERIFY(heartbeat);
        QTRY_VERIFY(QFileInfo::exists(fixture.startedPath()));
        QVERIFY(!QFileInfo::exists(QDir(fixture.root).filePath(QStringLiteral("first/release"))));
        QVERIFY(window.m_semanticStatusProcess != nullptr);
        QCOMPARE(readFixtureObject(fixture.startedPath()).value(QStringLiteral("args")).toArray(),
                 (QJsonArray{QStringLiteral("status"), QStringLiteral("--semantic-only"),
                             QStringLiteral("--json")}));
        QVERIFY(!QFileInfo::exists(fixture.downloadPath()));
        QVERIFY(fixture.release());
        const QString resultName = forDownload ? QStringLiteral("semantic.model.consent")
                                               : QStringLiteral("semantic.provider.setup");
        QTRY_VERIFY(window.m_semanticStatusDialog != nullptr
                    && window.m_semanticStatusDialog->objectName() == resultName);
        QVERIFY(window.m_semanticStatusProcess == nullptr);
        QVERIFY(!QFileInfo::exists(fixture.downloadPath()));
        window.cancelSemanticStatusRequest();
        QTRY_VERIFY(window.findChildren<QProcess *>(QStringLiteral("semantic.status.process")).isEmpty());
    }

    void semanticStatusRealHelperWithoutFeatureStore_data()
    {
        QTest::addColumn<bool>("forDownload");
        QTest::newRow("setup") << false;
        QTest::newRow("download") << true;
    }

    // The real native helper with a synthetic provider, before any analysis
    // has created a feature store: setup and the download consent still get
    // the provider's status, and canceling downloads nothing.
    void semanticStatusRealHelperWithoutFeatureStore()
    {
        QFETCH(bool, forDownload);
        const QString root = QDir(qEnvironmentVariable("MUZAITEN_STATE_ROOT")).filePath(QStringLiteral("real-helper"));
        const QString helper = QDir(root).filePath(QStringLiteral("muzaiten-features"));
        const QString provider = QDir(root).filePath(QStringLiteral("provider"));
        QVERIFY(QDir().mkpath(root));
        QVERIFY(QFile::link(QStringLiteral(MUZAITEN_FEATURES_BINARY), helper));
        QVERIFY(writeFixtureFile(provider, R"PY(#!/usr/bin/env python3
import json
import pathlib
import sys

here = pathlib.Path(__file__).resolve().parent
request = json.loads(sys.stdin.readline())
with open(here / "provider.log", "a") as log:
    log.write(json.dumps(request) + "\n")
operation = request["operation"]
result = {"capability": "clap", "protocol_versions": [1], "provider_version": "synthetic",
          "feature_revision": "synthetic-revision"}
if operation == "status":
    result.update(model={"present": False, "valid": False, "components": [], "source": "synthetic-source",
                         "license": "synthetic-license", "approximate_bytes": 1000000, "sha256": "0" * 64,
                         "cache_path": str(here / "model-cache")},
                  model_extra_installed=True, device="cpu")
elif operation != "capabilities":
    print(json.dumps({"protocol_version": 1, "request_id": request["request_id"], "event": "error",
                      "code": "unsupported", "message": operation}), flush=True)
    sys.exit(2)
print(json.dumps({"protocol_version": 1, "request_id": request["request_id"], "event": "result",
                  "result": result}), flush=True)
)PY"));
        QVERIFY(QFile::setPermissions(provider, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const QByteArray savedPath = qgetenv("PATH");
        qputenv("PATH", root.toUtf8() + ':' + savedPath);
        qputenv("MUZAITEN_FEATURES_CLAP", provider.toUtf8());
        const auto restore = qScopeGuard([&savedPath]() {
            qputenv("PATH", savedPath);
            qunsetenv("MUZAITEN_FEATURES_CLAP");
        });
        const auto requests = [&root]() {
            QList<QJsonObject> result;
            QFile log(QDir(root).filePath(QStringLiteral("provider.log")));
            if (log.open(QIODevice::ReadOnly)) {
                for (const QByteArray &line : log.readAll().split('\n')) {
                    if (!line.trimmed().isEmpty()) result << QJsonDocument::fromJson(line).object();
                }
            }
            return result;
        };

        AppCore core;
        MainWindow window(&core);
        QCOMPARE(window.resolveMuzaitenIndexBinary(), helper);
        QVERIFY(!QFileInfo::exists(core.featuresPath()));
        if (forDownload) window.downloadSemanticModel();
        else window.configureSemanticProvider();
        const QString resultName = forDownload ? QStringLiteral("semantic.model.consent")
                                               : QStringLiteral("semantic.provider.setup");
        QTRY_VERIFY_WITH_TIMEOUT(window.m_semanticStatusDialog != nullptr
                                     && window.m_semanticStatusDialog->objectName() == resultName, 15'000);
        auto *box = qobject_cast<QMessageBox *>(window.m_semanticStatusDialog.data());
        QVERIFY(box != nullptr);
        if (forDownload) QVERIFY2(box->text().contains(QStringLiteral("synthetic-source")), qPrintable(box->text()));
        else QCOMPARE(box->text(), QStringLiteral("model-missing"));
        bool statusSeen = false;
        for (const QJsonObject &request : requests()) {
            if (request.value(QStringLiteral("operation")).toString() == QLatin1String("status")) {
                statusSeen = true;
                QVERIFY(!request.value(QStringLiteral("parameters")).toObject().contains(QStringLiteral("features")));
            }
        }
        QVERIFY(statusSeen);
        window.cancelSemanticStatusRequest();
        QTRY_VERIFY(window.findChildren<QProcess *>(QStringLiteral("semantic.status.process")).isEmpty());
        QVERIFY(window.m_semanticStatusDialog == nullptr);
        for (const QJsonObject &request : requests()) {
            const QString operation = request.value(QStringLiteral("operation")).toString();
            QVERIFY2(operation == QLatin1String("capabilities") || operation == QLatin1String("status"),
                     qPrintable(operation));
        }
        QVERIFY(!QFileInfo::exists(core.featuresPath()));
    }

    void semanticStatusSetupResults_data()
    {
        QTest::addColumn<QString>("outcome");
        for (const char *outcome : {"success", "exit-error", "malformed", "timeout", "failed-start"}) {
            QTest::newRow(outcome) << QString::fromLatin1(outcome);
        }
    }

    void semanticStatusSetupResults()
    {
        QFETCH(QString, outcome);
        DelayedSemanticStatusFixture fixture;
        QVERIFY(fixture.install());
        QVERIFY(fixture.prepare(QStringLiteral("first"), semanticStatusFixture(),
                                outcome == QLatin1String("exit-error") ? 7 : 0,
                                outcome == QLatin1String("malformed")));
        if (outcome == QLatin1String("failed-start")) {
            QVERIFY(writeFixtureFile(fixture.binary, "#!/nonexistent-semantic-interpreter\n"));
        }
        AppCore core;
        QVERIFY(core.settings()->setSetting(QStringLiteral("analysis.semantic.providerPath"),
                                            QStringLiteral("/configured/provider")));
        MainWindow window(&core);
        window.configureSemanticProvider();
        QPointer<QProcess> process = window.m_semanticStatusProcess;
        if (outcome != QLatin1String("failed-start")) {
            QTRY_VERIFY(QFileInfo::exists(fixture.startedPath()));
            if (outcome == QLatin1String("timeout")) {
                QCOMPARE(window.m_semanticStatusTimeout->interval(), 45'000);
                QVERIFY(QMetaObject::invokeMethod(window.m_semanticStatusTimeout.data(), "timeout", Qt::DirectConnection));
            } else {
                QVERIFY(fixture.release());
            }
        }
        QTRY_VERIFY(window.m_semanticStatusDialog != nullptr
                    && window.m_semanticStatusDialog->objectName() == QLatin1String("semantic.provider.setup"));
        auto *box = qobject_cast<QMessageBox *>(window.m_semanticStatusDialog.data());
        QVERIFY(box != nullptr);
        const bool success = outcome == QLatin1String("success");
        QCOMPARE(box->text(), success ? QStringLiteral("provider-ready")
                                     : QStringLiteral("Provider status unavailable"));
        QVERIFY(box->informativeText().contains(QStringLiteral("Configured path: /configured/provider")));
        QVERIFY(box->informativeText().contains(success ? QStringLiteral("Resolved path: /isolated/provider")
                                                       : QStringLiteral("Resolved path: none")));
        QVERIFY(box->informativeText().contains(success ? QStringLiteral("Discovery source: saved")
                                                       : QStringLiteral("Discovery source: none")));
        if (outcome == QLatin1String("timeout")) {
            QVERIFY(box->informativeText().contains(QStringLiteral("timed out after 45 seconds")));
        }
        if (outcome == QLatin1String("failed-start")) {
            QVERIFY(box->informativeText().contains(QStringLiteral("Could not start")));
        }
        QVERIFY(!box->informativeText().contains(QChar(0x2014)));
        QVERIFY(box->detailedText().contains(QStringLiteral("uv tool install 'muzaiten-features-clap[model]'")));
        QVERIFY(messageButton(box, QStringLiteral("Choose executable…")) != nullptr);
        auto *automatic = messageButton(box, QStringLiteral("Use automatic discovery"));
        QVERIFY(automatic != nullptr);
        QTRY_VERIFY(process.isNull());
        automatic->click();
        QVERIFY(core.settings()->setting(QStringLiteral("analysis.semantic.providerPath")).isEmpty());
        QVERIFY(!window.m_semanticStatusPathTimer->isActive());
    }

    void semanticStatusSetupExecutableChoice_data()
    {
        QTest::addColumn<bool>("supersede");
        QTest::newRow("save") << false;
        QTest::newRow("superseded-picker") << true;
    }

    void semanticStatusSetupExecutableChoice()
    {
        QFETCH(bool, supersede);
        DelayedSemanticStatusFixture fixture;
        QVERIFY(fixture.install());
        AppCore core;
        MainWindow window(&core);
        window.configureSemanticProvider();
        QTRY_VERIFY(QFileInfo::exists(fixture.startedPath()));
        QVERIFY(fixture.release());
        QTRY_VERIFY(window.m_semanticStatusDialog != nullptr
                    && window.m_semanticStatusDialog->objectName() == QLatin1String("semantic.provider.setup"));
        auto *box = qobject_cast<QMessageBox *>(window.m_semanticStatusDialog.data());
        QVERIFY(box != nullptr);
        auto *choose = messageButton(box, QStringLiteral("Choose executable…"));
        QVERIFY(choose != nullptr);
        choose->click();
        auto *picker = qobject_cast<QFileDialog *>(window.m_semanticStatusDialog.data());
        QVERIFY(picker != nullptr);
        if (supersede) {
            QVERIFY(fixture.prepare(QStringLiteral("second")));
            window.downloadSemanticModel();
            emit picker->fileSelected(fixture.binary);
            QVERIFY(core.settings()->setting(QStringLiteral("analysis.semantic.providerPath")).isEmpty());
            QVERIFY(window.m_semanticStatusProcess != nullptr);
            window.cancelSemanticStatusRequest();
        } else {
            picker->selectFile(fixture.binary);
            QVERIFY(QMetaObject::invokeMethod(picker, "accept", Qt::DirectConnection));
            QCOMPARE(core.settings()->setting(QStringLiteral("analysis.semantic.providerPath")), fixture.binary);
            QVERIFY(!window.m_semanticStatusPathTimer->isActive());
        }
    }

    void semanticStatusDownloadConsent_data()
    {
        QTest::addColumn<bool>("offerAudio");
        QTest::addColumn<bool>("conversion");
        QTest::addColumn<QString>("components");
        QTest::newRow("full-bundle") << true << false << QStringLiteral("full");
        QTest::newRow("audio-bundle") << true << false << QStringLiteral("audio");
        QTest::newRow("conversion") << true << true << QStringLiteral("full");
        QTest::newRow("legacy-provider") << false << false << QStringLiteral("full");
    }

    void semanticStatusDownloadConsent()
    {
        QFETCH(bool, offerAudio);
        QFETCH(bool, conversion);
        QFETCH(QString, components);
        DelayedSemanticStatusFixture fixture;
        QVERIFY(fixture.install());
        QVERIFY(fixture.prepare(QStringLiteral("first"), semanticStatusFixture(offerAudio, conversion)));
        AppCore core;
        MainWindow window(&core);
        window.downloadSemanticModel();
        QTRY_VERIFY(QFileInfo::exists(fixture.startedPath()));
        QVERIFY(fixture.release());
        QTRY_VERIFY(window.m_semanticStatusDialog != nullptr
                    && window.m_semanticStatusDialog->objectName() == QLatin1String("semantic.model.consent"));
        auto *box = qobject_cast<QMessageBox *>(window.m_semanticStatusDialog.data());
        QVERIFY(box != nullptr);
        const QString consent = box->text();
        QVERIFY(consent.contains(QStringLiteral("Source: https://example.org/model")));
        QVERIFY(consent.contains(QStringLiteral("License: CC0-1.0")));
        QVERIFY(consent.contains(QStringLiteral("Download size: about 790 MB")));
        QCOMPARE(consent.contains(QStringLiteral("Conversion adds about 900 MB")), conversion);
        QCOMPARE(consent.contains(QStringLiteral("Audio only: about 285 MB")), offerAudio);
        QVERIFY(consent.contains(QStringLiteral("Cache: /isolated/model-cache")));
        QVERIFY(consent.contains(QStringLiteral("SHA-256: ") + QString(64, QLatin1Char('a'))));
        QVERIFY(!consent.contains(QChar(0x2014)));
        QVERIFY(!QFileInfo::exists(fixture.downloadPath()));
        auto *button = offerAudio ? messageButton(box, components == QLatin1String("audio")
                ? QStringLiteral("Audio only") : QStringLiteral("Full model"))
            : box->button(QMessageBox::Yes);
        QVERIFY(button != nullptr);
        button->click();
        QTRY_VERIFY(QFileInfo::exists(fixture.downloadPath()));
        QCOMPARE(readFixtureObject(fixture.downloadPath()).value(QStringLiteral("args")).toArray(),
                 (QJsonArray{QStringLiteral("model"), QStringLiteral("download"),
                             QStringLiteral("--components"), components, QStringLiteral("--progress=jsonl")}));
        QTRY_VERIFY(window.m_semanticModelProcess == nullptr);
        QCOMPARE(window.statusBar()->currentMessage(), QStringLiteral("Semantic model is ready"));
        QVERIFY(!window.m_semanticStatusPathTimer->isActive());
    }

    void semanticStatusDownloadFailures_data()
    {
        QTest::addColumn<QString>("outcome");
        for (const char *outcome : {"no-model", "exit-error", "malformed", "timeout", "failed-start"}) {
            QTest::newRow(outcome) << QString::fromLatin1(outcome);
        }
    }

    void semanticStatusDownloadFailures()
    {
        QFETCH(QString, outcome);
        DelayedSemanticStatusFixture fixture;
        QVERIFY(fixture.install());
        QVERIFY(fixture.prepare(QStringLiteral("first"), {},
                                outcome == QLatin1String("exit-error") ? 7 : 0,
                                outcome == QLatin1String("malformed")));
        if (outcome == QLatin1String("failed-start")) {
            QVERIFY(writeFixtureFile(fixture.binary, "#!/nonexistent-semantic-interpreter\n"));
        }
        AppCore core;
        MainWindow window(&core);
        window.downloadSemanticModel();
        QPointer<QProcess> process = window.m_semanticStatusProcess;
        if (outcome != QLatin1String("failed-start")) {
            QTRY_VERIFY(QFileInfo::exists(fixture.startedPath()));
            if (outcome == QLatin1String("timeout")) {
                QVERIFY(QMetaObject::invokeMethod(window.m_semanticStatusTimeout.data(), "timeout", Qt::DirectConnection));
            } else {
                QVERIFY(fixture.release());
            }
        }
        QTRY_VERIFY(window.m_semanticStatusProcess == nullptr);
        QVERIFY(window.m_semanticStatusDialog == nullptr);
        QVERIFY(!QFileInfo::exists(fixture.downloadPath()));
        QVERIFY(window.statusBar()->currentMessage().contains(QStringLiteral("open Semantic provider setup")));
        if (outcome == QLatin1String("timeout")) {
            QVERIFY(window.statusBar()->currentMessage().contains(QStringLiteral("timed out after 45 seconds")));
        }
        QTRY_VERIFY(process.isNull());
        QVERIFY(!window.m_semanticStatusPathTimer->isActive());
    }

    void semanticStatusPathWatchCancels_data()
    {
        QTest::addColumn<bool>("atConsent");
        QTest::newRow("preflight") << false;
        QTest::newRow("consent") << true;
    }

    void semanticStatusPathWatchCancels()
    {
        QFETCH(bool, atConsent);
        DelayedSemanticStatusFixture fixture;
        QVERIFY(fixture.install());
        AppCore core;
        MainWindow window(&core);
        window.downloadSemanticModel();
        const quint64 generation = window.m_semanticStatusGeneration;
        QPointer<QProcess> process = window.m_semanticStatusProcess;
        QTRY_VERIFY(QFileInfo::exists(fixture.startedPath()));
        if (atConsent) {
            QVERIFY(fixture.release());
            QTRY_VERIFY(window.m_semanticStatusDialog != nullptr
                        && window.m_semanticStatusDialog->objectName() == QLatin1String("semantic.model.consent"));
        }
        QVERIFY(core.settings()->setSetting(QStringLiteral("analysis.semantic.providerPath"),
                                            QStringLiteral("/changed/provider")));
        QTRY_VERIFY(window.m_semanticStatusGeneration != generation);
        QVERIFY(window.m_semanticStatusDialog == nullptr);
        QVERIFY(window.m_semanticStatusProcess == nullptr);
        QVERIFY(!window.m_semanticStatusPathTimer->isActive());
        QVERIFY(fixture.release());
        QTRY_VERIFY(process.isNull());
        QVERIFY(!QFileInfo::exists(fixture.downloadPath()));
    }

    void semanticStatusStaleDownload_data()
    {
        QTest::addColumn<bool>("atConsent");
        QTest::addColumn<QString>("action");
        for (bool atConsent : {false, true}) {
            for (const char *action : {"cancel", "setup", "download", "provider-path", "features-path",
                                       "binary-path", "close", "destroy"}) {
                const QByteArray tag = QByteArray(atConsent ? "consent-" : "preflight-") + action;
                QTest::newRow(tag.constData()) << atConsent << QString::fromLatin1(action);
            }
        }
    }

    void semanticStatusStaleDownload()
    {
        QFETCH(bool, atConsent);
        QFETCH(QString, action);
        DelayedSemanticStatusFixture fixture;
        QVERIFY(fixture.install());
        const QVariant savedDataDir = qApp->property("muzaiten.dataDir");
        const auto restoreDataDir = qScopeGuard([&]() { qApp->setProperty("muzaiten.dataDir", savedDataDir); });
        AppCore core;
        auto window = std::make_unique<MainWindow>(&core);
        window->downloadSemanticModel();
        const quint64 oldGeneration = window->m_semanticStatusGeneration;
        QPointer<QProcess> oldProcess = window->m_semanticStatusProcess;
        QTRY_VERIFY(QFileInfo::exists(fixture.startedPath()));
        QPointer<QAbstractButton> staleAccept;
        if (atConsent) {
            QVERIFY(fixture.release());
            QTRY_VERIFY(window->m_semanticStatusDialog != nullptr
                        && window->m_semanticStatusDialog->objectName() == QLatin1String("semantic.model.consent"));
            auto *box = qobject_cast<QMessageBox *>(window->m_semanticStatusDialog.data());
            QVERIFY(box != nullptr);
            staleAccept = messageButton(box, QStringLiteral("Full model"));
            QVERIFY(staleAccept != nullptr);
        }
        if (action == QLatin1String("cancel")) {
            if (atConsent) window->m_semanticStatusDialog->reject();
            else window->m_semanticStatusDialog->findChild<QDialogButtonBox *>()
                ->button(QDialogButtonBox::Cancel)->click();
        } else if (action == QLatin1String("setup") || action == QLatin1String("download")) {
            QVERIFY(fixture.prepare(QStringLiteral("second")));
            if (action == QLatin1String("setup")) window->configureSemanticProvider();
            else window->downloadSemanticModel();
        } else if (action == QLatin1String("provider-path")) {
            QVERIFY(core.settings()->setSetting(QStringLiteral("analysis.semantic.providerPath"),
                                                QStringLiteral("/changed/provider")));
        } else if (action == QLatin1String("features-path")) {
            qApp->setProperty("muzaiten.dataDir", QDir(fixture.root).filePath(QStringLiteral("other-data")));
        } else if (action == QLatin1String("binary-path")) {
            QVERIFY(QFile::rename(fixture.binary, fixture.binary + QStringLiteral(".retired")));
        } else if (action == QLatin1String("close")) {
            window->close();
        } else {
            window.reset();
        }
        if (staleAccept != nullptr) staleAccept->click();
        QVERIFY(fixture.release());
        if (window != nullptr) {
            // Exercise an obsolete completion even when cancellation killed the helper first.
            window->finishSemanticStatusRequest(oldGeneration, true, semanticStatusFixture(), {});
            QTRY_VERIFY(window->m_semanticStatusGeneration != oldGeneration);
        }
        QTRY_VERIFY(oldProcess.isNull());
        QVERIFY(!QFileInfo::exists(fixture.downloadPath()));
        if (action == QLatin1String("setup") || action == QLatin1String("download")) {
            QTRY_VERIFY(QFileInfo::exists(fixture.startedPath(QStringLiteral("second"))));
            QVERIFY(window->m_semanticStatusProcess != nullptr);
            QVERIFY(fixture.release(QStringLiteral("second")));
            const QString expected = action == QLatin1String("setup") ? QStringLiteral("semantic.provider.setup")
                                                                     : QStringLiteral("semantic.model.consent");
            QTRY_VERIFY(window->m_semanticStatusDialog != nullptr
                        && window->m_semanticStatusDialog->objectName() == expected);
            window->cancelSemanticStatusRequest();
        } else if (window != nullptr) {
            QVERIFY(window->m_semanticStatusDialog == nullptr);
            QVERIFY(window->m_semanticStatusProcess == nullptr);
        }
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!QFileInfo::exists(fixture.downloadPath()));
        if (window != nullptr) {
            QVERIFY(window->findChildren<QProcess *>(QStringLiteral("semantic.status.process")).isEmpty());
        }
    }

    void constructsAndNavigatesEveryMainView()
    {
        AppCore core;
        MainWindow window(&core);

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
        AppCore core;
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
        MainWindow window(&core);
        core.player()->resetQueue({first}, 0, 1);
        QVERIFY(window.showDemoNowPlaying(second.path, true, 0.5));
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
        QVERIFY(window.showDemoNowPlaying(second.path, false, 0.5));
        QCOMPARE(core.player()->queue().size(), 2);
        QVERIFY(window.showDemoNowPlaying(QStringLiteral("no such song"), false, 0.5));
        QCOMPARE(core.player()->currentTrack().path, first.path);
        core.player()->resetQueue({});
        QVERIFY(window.showDemoNowPlaying(QStringLiteral("no such song"), false, 0.5));
        QVERIFY(!core.player()->currentTrack().path.isEmpty());
        QCOMPARE(core.player()->queue().size(), 1);
        QVERIFY(window.showDemoAlbum(QStringLiteral("absent artist"), QStringLiteral("absent album")));
        QCOMPARE(window.m_artistSidebar->currentArtistName(), QStringLiteral("Artist"));
        QCOMPARE(window.m_albumGrid->currentAlbumTitle(), QStringLiteral("Album"));
        window.showDemoLibraryTrack(QStringLiteral("artist second"));
        QCOMPARE(window.m_trackTable->rowCount(), 2);
        QCOMPARE(window.m_trackTable->searchDocuments().at(window.m_trackTable->currentRow()).fields.first().text,
                 QStringLiteral("Second"));
        window.showDemoFileExplorer(true, QStringLiteral("/demo/"), QStringLiteral("second artist"));
        QCOMPARE(window.m_libraryFileExplorer->currentDirectory(), QStringLiteral("/demo"));
        auto *tree = window.m_libraryFileExplorer->findChild<QTreeWidget *>();
        QVERIFY(tree != nullptr && tree->currentItem() != nullptr);
        QVERIFY(tree->currentItem()->text(0).contains(QStringLiteral("Second"), Qt::CaseInsensitive));
    }

    void demoSelectsPlaylistAndBothFileExplorers()
    {
        AppCore core;
        MainWindow window(&core);
        const qint64 one = window.m_playlistDb->createPlaylist(QStringLiteral("One"));
        const qint64 two = window.m_playlistDb->createPlaylist(QStringLiteral("Two"));
        QVERIFY(one > 0 && two > 0);
        PlaylistItem item;
        item.titleSnapshot = QStringLiteral("First song");
        item.trackPath = QStringLiteral("/demo/first.flac");
        QVERIFY(window.m_playlistDb->addItem(two, item) > 0);
        item.titleSnapshot = QStringLiteral("Selected song");
        item.trackPath = QStringLiteral("/demo/selected.flac");
        QVERIFY(window.m_playlistDb->addItem(two, item) > 0);
        window.showDemoPlaylist(QStringLiteral("two"), QStringLiteral("Selected"));
        QCOMPARE(window.m_mainView, MainView::Playlist);
        QCOMPARE(window.m_playlistView->currentPlaylistId(), two);
        auto *table = window.m_playlistView->findChild<QTableView *>(QStringLiteral("PlaylistItemTable"));
        QVERIFY(table != nullptr);
        QCOMPARE(table->currentIndex().row(), 1);
        window.showDemoPlaylist(QStringLiteral("absent"), QStringLiteral("absent"));
        QCOMPARE(window.m_playlistView->currentPlaylistId(), window.m_playlistDb->playlists().first().id);
        window.showDemoFileExplorer(true, QStringLiteral("/does-not-exist"), QStringLiteral("absent"));
        QCOMPARE(window.m_mainView, MainView::LibraryFileExplorer);
        QCOMPARE(window.m_libraryFileExplorer->currentDirectory(), QString());
        window.showDemoFileExplorer(false, m_stateRoot.path(), QStringLiteral("absent"));
        QCOMPARE(window.m_mainView, MainView::FreeRoamFileExplorer);
        QCOMPARE(window.m_freeRoamFileExplorer->currentDirectory(), m_stateRoot.path());
        QVERIFY(window.showDemoAlbum(QStringLiteral("absent"), QStringLiteral("absent")));
        QCOMPARE(window.m_mainView, MainView::LibraryPanels);
    }

    void demoProfileSuppressesPlaybackRestoreAndScrobbling()
    {
        qApp->setProperty("muzaiten.demoScreensDir", QStringLiteral("isolated-demo"));
        const auto restore = qScopeGuard([] { qApp->setProperty("muzaiten.demoScreensDir", QVariant()); });
        AppCore core;
        const auto closeWindow = qScopeGuard([&core] {
            delete core.m_window;
            core.m_window = nullptr;
        });
        core.showWindow();
        QVERIFY(core.scrobbleOffline());
        QVERIFY(core.window()->scrobbleOffline());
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
            QVERIFY2(seed.setSetting(QStringLiteral("listenbrainz.token"), QStringLiteral("official-token")),
                     qPrintable(seed.lastError()));
        }

        AppCore core;
        const ScrobbleDestinationSet loaded = core.scrobbleDestinations();
        QVERIFY(loaded.find(validId) != nullptr);
        QVERIFY(loaded.find(discardedId) == nullptr);
        QCOMPARE(core.database()->setting(validKey), QStringLiteral("valid-token"));
        QCOMPARE(core.database()->setting(discardedKey), QString());
        QCOMPARE(core.database()->setting(QStringLiteral("listenbrainz.token")), QStringLiteral("official-token"));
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
        }

        AppCore core;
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
        AppCore core;
        MainWindow window(&core);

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
        AppCore core;
        MainWindow window(&core);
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

    void radioUiStateSurvivesWindowRebuild()
    {
        AppCore core;
        core.player()->resetQueue(syntheticQueueTracks(3), 1, 3);
        core.setRadioLoading(true);
        core.showWindow();
        QVERIFY(core.window() != nullptr);

        core.player()->setRadioActive(true);
        QVERIFY(core.window()->m_playerBar->m_radioActive);
        QVERIFY(core.window()->m_playerBar->m_radio->isChecked());

        core.releaseWindow();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCoreApplication::processEvents();
        QVERIFY(core.window() == nullptr);
        core.player()->injectTracks(syntheticQueueTracks(4).mid(3));
        core.player()->setShuffleMode(ShuffleMode::Queue);
        const QStringList liveQueue = trackPaths(core.player()->queue());
        const QString identity = core.queueSession()->queueId();

        core.showWindow();
        QVERIFY(core.window() != nullptr);
        QVERIFY(core.window()->m_playerBar->m_radioActive);
        QCOMPARE(trackPaths(core.player()->queue()), liveQueue);
        QCOMPARE(core.player()->queueIndex(), 1);
        QCOMPARE(core.player()->playNextInsertIndex(), 3);
        QCOMPARE(core.player()->shuffleMode(), ShuffleMode::Queue);
        QCOMPARE(core.queueSession()->queueId(), identity);
        QCOMPARE(core.window()->m_queueStore->tracks().size(), 4);
        QVERIFY(core.window()->m_playerBar->m_radio->isChecked());
        QVERIFY(core.window()->m_playerBar->m_radio->isVisible());
        QVERIFY(core.window()->m_playerBar->m_stopRadioAction->isEnabled());
        QVERIFY(core.window()->m_radioProgress->isVisible());

        core.stopRadio();
        core.releaseWindow();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCoreApplication::processEvents();
    }

    void startupDsdTakeoverWaitsForFirstWindow()
    {
        FakeAudioGraph graph;
        FakeCard card;
        card.pwId = 42;
        card.cardIndex = 999;
        card.stableId = QStringLiteral("test-startup-dsd");
        card.description = QStringLiteral("Test DSD card");
        graph.cards.append(card);

        Track dsd;
        // The queue's codec exercises DSD planning before decoding; a WAV
        // container keeps unrelated metadata probes on a valid media file.
        dsd.path = m_stateRoot.filePath(QStringLiteral("startup.wav"));
        dsd.filename = QStringLiteral("startup.wav");
        dsd.codec = QStringLiteral("dsf");
        QVERIFY(writeSilentWav(dsd.path));

        Track next;
        next.path = m_stateRoot.filePath(QStringLiteral("next.wav"));
        next.filename = QStringLiteral("next.wav");
        next.codec = QStringLiteral("wav");
        QVERIFY(writeSilentWav(next.path));

        {
            AppCore saved;
            if (!saved.backend()->dsdSupport().nativePassthrough) {
                QSKIP("Native DSD plugins are not installed");
            }
            PlaybackProfile profile = saved.activePlaybackProfile();
            profile.mode = QStringLiteral("shared");
            profile.allowResample = false;
            profile.deviceId = card.stableId;
            profile.device = QStringLiteral("hw:999");
            QVERIFY(saved.saveActivePlaybackProfile(profile));
            saved.player()->resetQueue({dsd, next}, 0);
            saved.queueSession()->saveQueueState();
            const QJsonObject playback{{QStringLiteral("queueIndex"), 0},
                                       {QStringLiteral("trackPath"), dsd.path},
                                       {QStringLiteral("positionMs"), QStringLiteral("42000")},
                                       {QStringLiteral("state"), QStringLiteral("paused")}};
            QVERIFY(saved.settings()->setSetting(QStringLiteral("playback.state"),
                QString::fromUtf8(QJsonDocument(playback).toJson(QJsonDocument::Compact))));
        }

        AppCore restored;
        QCOMPARE(restored.player()->queueIndex(), 0);
        QCOMPARE(restored.player()->currentTrack().path, dsd.path);
        const auto pending = restored.player()->pendingDsdTakeoverRequest();
        QVERIFY(pending.has_value());
        QCOMPARE(pending->track.path, dsd.path);
        QCOMPARE(pending->device, QStringLiteral("hw:999"));
        QCOMPARE(pending->resumePositionMs, qint64{42000});
        QCOMPARE(restored.backend()->state(), PlaybackBackend::State::Stopped);
        QVERIFY(restored.window() == nullptr);
        restored.m_storageWarnings.append(QStringLiteral("Synthetic storage warning"));
        restored.showWindow();
        QVERIFY(restored.window()->m_dsdTakeoverPromptActive);
        QCOMPARE(restored.window()->m_pendingDsdTakeoverDevice, QStringLiteral("hw:999"));
        QVERIFY(restored.window()->statusBar()->currentMessage().contains(QStringLiteral("DSD needs")));
        QCOMPARE(restored.player()->queueIndex(), 0);
    }

    void dsdPlannerSurvivesWindowRelease()
    {
        FakeAudioGraph graph;
        FakeCard card;
        card.pwId = 43;
        card.cardIndex = 999;
        card.stableId = QStringLiteral("test-headless-dsd");
        card.description = QStringLiteral("Test headless DSD card");
        graph.cards.append(card);
        AppCore core;
        if (!core.backend()->dsdSupport().nativePassthrough) {
            QSKIP("Native DSD plugins are not installed");
        }
        core.m_window = new MainWindow(&core);
        QPointer<MainWindow> released = core.window();
        core.releaseWindow();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCoreApplication::processEvents();
        QVERIFY(released.isNull());

        PlaybackProfile active = core.activePlaybackProfile();
        active.mode = QStringLiteral("shared");
        active.allowResample = false;
        active.deviceId = card.stableId;
        active.device = QStringLiteral("hw:999");
        core.setActivePlaybackProfile(active);
        core.m_window = new MainWindow(&core);
        QCOMPARE(core.window()->m_playbackProfile.allowResample, false);
        core.releaseWindow();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCoreApplication::processEvents();
        QVERIFY(core.window() == nullptr);

        const QString path = m_stateRoot.filePath(QStringLiteral("headless.dsf"));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("synthetic"), qint64{9});
        file.close();

        Track track;
        track.path = path;
        track.filename = QStringLiteral("headless.dsf");
        track.codec = QStringLiteral("dsf");
        QString skipReason;
        connect(core.player(), &PlayerCore::trackStartSkipped, &core,
                [&skipReason](const Track &, const QString &reason) { skipReason = reason; });
        core.player()->appendTracks({track});
        core.player()->playAt(0);
        QVERIFY(skipReason.contains(QStringLiteral("Open the window")));
    }

    void outputChoiceRemainsActiveWhenStorageRejectsIt()
    {
        AppCore core;
        const QString saved = core.database()->setting(QStringLiteral("playback.profile"));
        QSqlDatabase library;
        for (const QString &name : QSqlDatabase::connectionNames()) {
            if (!name.startsWith(QStringLiteral("main-"))) continue;
            const QSqlDatabase candidate = QSqlDatabase::database(name, false);
            if (candidate.databaseName() == core.databasePath()) {
                library = candidate;
                break;
            }
        }
        QVERIFY(library.isValid());
        QSqlQuery query(library);
        QVERIFY(query.exec(QStringLiteral("PRAGMA query_only=ON")));

        PlaybackProfile active = core.activePlaybackProfile();
        active.sharedEndpoint = QStringLiteral("synthetic-output");
        active.allowResample = false;
        QVERIFY(!core.saveActivePlaybackProfile(active));
        QVERIFY(!core.playbackProfileSaveError().isEmpty());
        QCOMPARE(core.activePlaybackProfile().sharedEndpoint, QStringLiteral("synthetic-output"));
        QCOMPARE(core.database()->setting(QStringLiteral("playback.profile")), saved);
        QVERIFY(query.exec(QStringLiteral("PRAGMA query_only=OFF")));

        core.saveAdoptedSharedEndpoint(QStringLiteral("mixer-output"), QStringLiteral("Mixer"));
        const PlaybackProfile stored = playbackProfileFromJson(
            core.database()->setting(QStringLiteral("playback.profile")));
        QCOMPARE(stored.sharedEndpoint, QStringLiteral("mixer-output"));
        QCOMPARE(stored.allowResample, false);
        QVERIFY(core.playbackProfileSaveError().isEmpty());

        MainWindow window(&core);
        QCOMPARE(window.m_playbackProfile.sharedEndpoint, QStringLiteral("mixer-output"));
        QCOMPARE(window.m_playbackProfile.allowResample, false);

        QVERIFY(query.exec(QStringLiteral("PRAGMA query_only=ON")));
        PlaybackProfile changed = window.m_playbackProfile;
        changed.sharedEndpoint = QStringLiteral("session-only-output");
        QTest::ignoreMessage(QtWarningMsg,
            QRegularExpression(QStringLiteral("^muzaiten: could not save output profile: ")));
        window.applyProfileTransition(window.m_playbackProfile, changed);
        QVERIFY(window.statusBar()->currentMessage().contains(QStringLiteral("could not save it")));
        QCOMPARE(core.activePlaybackProfile().sharedEndpoint, QStringLiteral("session-only-output"));
        QVERIFY(query.exec(QStringLiteral("PRAGMA query_only=OFF")));
    }

    void failedMixPreservesActiveRadioRefill()
    {
        AppCore core;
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

        AppCore core;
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

    void failedRadioStartsDoNotCreateSnapshots()
    {
        AppCore core;
        MainWindow window(&core);
        Track current;
        current.path = QStringLiteral("/failed-radio-start.flac");
        window.m_player->resetQueue({current}, 0);
        const QString queueId = window.m_queueSnapshotStore->queueId();
        QVERIFY(!queueId.isEmpty());

        window.startMix(QStringLiteral("rediscovery"));
        window.startArtistRadio(QStringLiteral("Missing Artist"));
        QTRY_VERIFY_WITH_TIMEOUT(!core.radioLoading(), 10000);
        QTRY_COMPARE_WITH_TIMEOUT(window.statusBar()->currentMessage(),
                                  QStringLiteral("Not enough listening data for this mix yet"), 10000);

        QCOMPARE(window.m_player->queue().size(), 1);
        QCOMPARE(window.m_player->queue().first().path, current.path);
        QCOMPARE(window.m_queueSnapshotStore->queueId(), queueId);
        QCOMPARE(window.loadQueueSnapshotsRoot().value(QStringLiteral("radioBacklog")).toArray().size(), 0);
        QVERIFY(!core.player()->radioActive());
    }

    void repairsMissingRestoredFreeRoamDirectory()
    {
        QTemporaryDir browsingRoot;
        QVERIFY(browsingRoot.isValid());
        const QString missing = browsingRoot.filePath(QStringLiteral("gone"));

        AppCore core;
        QJsonObject stored{
            {QStringLiteral("freeRoamDirectory"), missing},
            {QStringLiteral("unrelated"), QStringLiteral("preserved")},
        };
        core.settings()->setSetting(QStringLiteral("mainWindow.view"),
                                    QString::fromUtf8(QJsonDocument(stored).toJson(QJsonDocument::Compact)));

        MainWindow window(&core);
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

        AppCore core;
        QJsonObject stored{
            {QStringLiteral("freeRoamDirectory"), stale},
            {QStringLiteral("unrelated"), QStringLiteral("preserved")},
        };
        core.settings()->setSetting(QStringLiteral("mainWindow.view"),
                                    QString::fromUtf8(QJsonDocument(stored).toJson(QJsonDocument::Compact)));

        MainWindow window(&core);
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

        AppCore core;
        MainWindow window(&core);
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

        AppCore core;
        QJsonObject stored{
            {QStringLiteral("freeRoamDirectory"), unreadable},
            {QStringLiteral("unrelated"), QStringLiteral("preserved")},
        };
        core.settings()->setSetting(QStringLiteral("mainWindow.view"),
                                    QString::fromUtf8(QJsonDocument(stored).toJson(QJsonDocument::Compact)));

        MainWindow window(&core);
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

        AppCore core;
        MainWindow window(&core);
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

    void overlappingProfileTransitionsIgnoreStopAfterTrigger()
    {
        FakeAudioGraph graph;
        QTemporaryDir audioRoot;
        QVERIFY(audioRoot.isValid());
        QFile audioFile(audioRoot.filePath(QStringLiteral("profile-transition.wav")));
        QVERIFY(audioFile.open(QIODevice::WriteOnly));
        audioFile.close();

        AppCore core;
        MainWindow window(&core);
        Track track;
        track.path = audioFile.fileName();
        window.m_player->resetQueue({track}, 0);

        const QList<QTimer *> existingTimers = window.findChildren<QTimer *>();
        PlaybackProfile next = window.m_playbackProfile;
        next.device = QStringLiteral("hw:stop-after-profile-test");
        const auto scheduleTransition = [&]() {
            window.applyOutputProfile(next, next.device, -1, 0, 0, true, true);
        };
        scheduleTransition();
        scheduleTransition();

        QList<QTimer *> transitionTimers;
        for (QTimer *timer : window.findChildren<QTimer *>()) {
            if (!existingTimers.contains(timer) && timer->interval() == 1000) {
                transitionTimers.append(timer);
            }
        }
        QCOMPARE(transitionTimers.size(), 2);

        emit core.player()->stopAfterTriggered();
        for (QTimer *timer : transitionTimers) {
            for (int tick = 0; tick < 10; ++tick) {
                QVERIFY(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
            }
        }
        QVERIFY(!window.m_playback->hasSource());
    }

    void sharedEndpointPersistsAndIsSurfaced()
    {
        AppCore core;
        MainWindow window(&core);
        window.m_playbackProfile.sharedEndpoint = QStringLiteral("desk_dac");
        window.m_playbackProfile.sharedEndpointLabel = QStringLiteral("Desk DAC");
        window.m_playbackProfile.sharedEndpointFallback = true;
        window.savePlaybackProfile();
        window.m_playbackProfile = PlaybackProfile{};
        window.loadPlaybackProfile();
        QCOMPARE(window.m_playbackProfile.sharedEndpoint, QStringLiteral("desk_dac"));
        QCOMPARE(window.m_playbackProfile.sharedEndpointLabel, QStringLiteral("Desk DAC"));
        QVERIFY(window.m_playbackProfile.sharedEndpointFallback);

        // The silent test sink cannot route to an endpoint: that is shown,
        // in the status bar and over IPC, rather than quietly ignored.
        QVERIFY(!window.m_outputIndicator->isHidden());
        QCOMPARE(window.m_outputIndicator->text(), QStringLiteral("Output choice unsupported"));
        const QJsonObject output = core.ipcStatus().value(QStringLiteral("output")).toObject();
        QCOMPARE(output.value(QStringLiteral("route")).toString(), QStringLiteral("unsupported"));
        QCOMPARE(output.value(QStringLiteral("preferred")).toString(), QStringLiteral("desk_dac"));

        // A choice made in a mixer, as reported by the backend, is saved.
        emit window.m_playback->sharedEndpointChosenExternally(QStringLiteral("virtual_mix"),
                                                                QStringLiteral("Virtual mix"));
        QCOMPARE(window.m_playbackProfile.sharedEndpoint, QStringLiteral("virtual_mix"));
        const QJsonObject saved = QJsonDocument::fromJson(
            window.m_database->setting(QStringLiteral("playback.profile")).toUtf8()).object();
        QCOMPARE(saved.value(QStringLiteral("sharedEndpoint")).toString(), QStringLiteral("virtual_mix"));
        QCOMPARE(saved.value(QStringLiteral("sharedEndpointLabel")).toString(), QStringLiteral("Virtual mix"));

        window.m_playbackProfile = PlaybackProfile{};
        window.savePlaybackProfile();
        window.loadPlaybackProfile();
        QVERIFY(window.m_outputIndicator->isHidden());
    }

    // The selected direct card is gone and another card now has its number:
    // nothing may open, take over or release that other card, and playback
    // waits visibly instead.
    void directIdentityRefusesReusedNumber()
    {
        FakeAudioGraph graph;
        graph.cards = {{41, 2, QStringLiteral("alsa_card.b"), QStringLiteral("Card B")}};
        QTemporaryDir audioRoot;
        QVERIFY(audioRoot.isValid());
        const QString audioPath = audioRoot.filePath(QStringLiteral("direct.wav"));
        QVERIFY(writeSilentWav(audioPath));

        AppCore core;
        MainWindow window(&core);
        window.m_playbackProfile = directProfile(QStringLiteral("alsa_card.a"), QStringLiteral("hw:2"));
        window.savePlaybackProfile();
        window.loadPlaybackProfile();
        QCOMPARE(window.m_playbackProfile.device, QStringLiteral("hw:2"));

        emit window.m_playback->errorOccurred(QStringLiteral("Device or resource busy"));
        QVERIFY(window.m_takeOverDeviceButton->isHidden());
        window.attemptDeviceTakeover();

        Track track;
        track.path = audioPath;
        window.m_player->resetQueue({track}, 0);
        window.m_player->playAt(0);
        QCOMPARE(window.m_playback->state(), PlaybackBackend::State::Buffering);
        QCOMPARE(window.m_playback->outputStatus().preferredLabel, QStringLiteral("Card A"));
        QVERIFY(!window.m_outputIndicator->isHidden());
        QCOMPARE(window.m_outputIndicator->text(), QStringLiteral("Waiting for Card A"));

        window.applyProfileTransition(window.m_playbackProfile, window.m_playbackProfile.toSharedMode());
        QVERIFY2(graph.profileSwitches.isEmpty(), "card B was switched");
        window.m_playback->stop();
    }

    // Waiting for a card to change hands reads PipeWire without blocking the
    // window: the wait returns at once, finishes once the graph shows the
    // card's new sink, and a newer output choice ends it unfinished.
    void deviceOwnershipWaitDoesNotBlockTheWindow()
    {
        FakeAudioGraph graph;
        graph.cards = {{42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A"), true, false}};
        graph.readDelayMs = 300;
        AppCore core;
        MainWindow window(&core);

        int finished = 0;
        QElapsedTimer clock;
        clock.start();
        window.waitForDeviceOwnership(QStringLiteral("hw:3"), QStringLiteral("alsa_card.a"), /*wantHeld=*/true,
                                      /*previousSinkNodeId=*/-1, [&finished]() { ++finished; });
        QVERIFY(clock.elapsed() < 200);
        QCOMPARE(finished, 0);
        QTRY_VERIFY(graph.dumps >= 1);
        QCOMPARE(finished, 0);
        graph.cards[0].hasSink = true;
        QTRY_COMPARE_WITH_TIMEOUT(finished, 1, 5000);

        graph.cards[0].hasSink = false;
        window.waitForDeviceOwnership(QStringLiteral("hw:3"), QStringLiteral("alsa_card.a"), /*wantHeld=*/true,
                                      /*previousSinkNodeId=*/-1, [&finished]() { ++finished; });
        ++window.m_outputTransitionGeneration;
        graph.cards[0].hasSink = true;
        const int readsBefore = graph.dumps;
        QTest::qWait(1800);
        QCOMPARE(finished, 1);
        QVERIFY(graph.dumps <= readsBefore + 1);
    }

    // The DSD takeover countdown names the device it looked up when the
    // question opened instead of asking PipeWire again every second.
    void dsdPromptLooksUpItsDeviceOnce()
    {
        FakeAudioGraph graph;
        graph.cards = {{42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A")}};
        AppCore core;
        MainWindow window(&core);
        window.m_playbackProfile = directProfile(QStringLiteral("alsa_card.a"), QStringLiteral("hw:3"));
        window.showDsdTakeoverPrompt(Track{}, QStringLiteral("hw:3"));
        const int reads = graph.dumps;
        for (int tick = 0; tick < 3; ++tick) {
            window.updateDsdTakeoverPromptText();
        }
        QCOMPARE(graph.dumps, reads);
        QVERIFY(window.statusBar()->currentMessage().startsWith(QStringLiteral("DSD needs Card A.")));
        window.resolveDsdTakeoverPrompt(false);
    }

    // The same card reconnected under another number is found again on the
    // next check, without restarting or saving the profile.
    void directIdentityRecoversAtNewNumber()
    {
        FakeAudioGraph graph;
        graph.cards = {{41, 2, QStringLiteral("alsa_card.b"), QStringLiteral("Card B")}};
        QTemporaryDir audioRoot;
        QVERIFY(audioRoot.isValid());
        const QString audioPath = audioRoot.filePath(QStringLiteral("direct.wav"));
        QVERIFY(writeSilentWav(audioPath));

        AppCore core;
        MainWindow window(&core);
        window.m_playbackProfile = directProfile(QStringLiteral("alsa_card.a"), QStringLiteral("hw:2"));
        window.m_playback->setProfile(window.m_playbackProfile);
        Track track;
        track.path = audioPath;
        window.m_player->resetQueue({track}, 0);
        window.m_player->playAt(0);
        QCOMPARE(window.m_playback->state(), PlaybackBackend::State::Buffering);

        graph.cards.append({42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A"), false, false});
        emit window.m_directDevices->cardsChanged();
        QTRY_COMPARE_WITH_TIMEOUT(window.m_playback->state(), PlaybackBackend::State::Playing, 5000);
        QCOMPARE(window.m_playback->outputStatus().route, OutputStatus::Route::Direct);
        QCOMPARE(core.directDevices()->resolve(QStringLiteral("alsa_card.a"), QStringLiteral("hw:2")).hwPath,
                 QStringLiteral("hw:3"));
        QVERIFY(graph.profileSwitches.isEmpty());
        window.m_playback->stop();
    }

    // The card is unplugged and another takes its number while a takeover
    // waits for ownership: the wait must not act on the newcomer.
    void identityChangeDuringOwnershipWaitIsCaught()
    {
        FakeAudioGraph graph;
        graph.cards = {{42, 2, QStringLiteral("alsa_card.a"), QStringLiteral("Card A")}};
        QTemporaryDir audioRoot;
        QVERIFY(audioRoot.isValid());
        const QString audioPath = audioRoot.filePath(QStringLiteral("direct.wav"));
        QVERIFY(writeSilentWav(audioPath));

        AppCore core;
        MainWindow window(&core);
        window.m_playbackProfile = directProfile(QStringLiteral("alsa_card.a"), QStringLiteral("hw:2"));
        window.m_playback->setProfile(window.m_playbackProfile);
        Track track;
        track.path = audioPath;
        window.m_player->resetQueue({track}, 0);

        const QList<QTimer *> existingTimers = window.findChildren<QTimer *>();
        window.attemptDeviceTakeover();
        const QVector<QPair<int, int>> takenOver{{42, 0}};
        QCOMPARE(graph.profileSwitches, takenOver);
        QTimer *wait = nullptr;
        for (QTimer *timer : window.findChildren<QTimer *>()) {
            if (!existingTimers.contains(timer) && timer->interval() == 1000) {
                wait = timer;
            }
        }
        QVERIFY(wait != nullptr);

        graph.cards = {{41, 2, QStringLiteral("alsa_card.b"), QStringLiteral("Card B"), false, false}};
        window.m_directDevices->invalidate();
        QVERIFY(QMetaObject::invokeMethod(wait, "timeout", Qt::DirectConnection));
        QTRY_COMPARE_WITH_TIMEOUT(window.m_playback->state(), PlaybackBackend::State::Buffering, 3000);
        QCOMPARE(graph.profileSwitches, takenOver);
        window.m_playback->stop();
    }

    // A delayed step of an output change that has since been superseded must
    // not reinstate its profile.
    void supersededOutputChangeStandsDown()
    {
        FakeAudioGraph graph;
        graph.cards = {{42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A"), false, true}};
        AppCore core;
        MainWindow window(&core);
        const QList<QTimer *> existingTimers = window.findChildren<QTimer *>();
        window.applyOutputProfile(directProfile(QStringLiteral("alsa_card.a"), QStringLiteral("hw:3")),
                                  QString(), -1, -1, 0, false, false);
        QTimer *wait = nullptr;
        for (QTimer *timer : window.findChildren<QTimer *>()) {
            if (!existingTimers.contains(timer) && timer->interval() == 1000) {
                wait = timer;
            }
        }
        QVERIFY(wait != nullptr);
        window.applyOutputProfile(PlaybackProfile{}, QString(), -1, -1, 0, false, false);
        QCOMPARE(window.m_playback->outputStatus().route, OutputStatus::Route::System);
        for (int tick = 0; tick < 10; ++tick) {
            QVERIFY(QMetaObject::invokeMethod(wait, "timeout", Qt::DirectConnection));
        }
        QCOMPARE(window.m_playback->outputStatus().route, OutputStatus::Route::System);
    }

    // Direct opens keep resolving the card after the window is gone while
    // playback continues headless.
    void directCheckOutlivesTheWindow()
    {
        FakeAudioGraph graph;
        graph.cards = {{42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A"), false, false}};
        QTemporaryDir audioRoot;
        QVERIFY(audioRoot.isValid());
        const QString audioPath = audioRoot.filePath(QStringLiteral("headless.wav"));
        QVERIFY(writeSilentWav(audioPath));

        AppCore core;
        {
            MainWindow window(&core);
        }
        core.m_playback->setProfile(directProfile(QStringLiteral("alsa_card.a"), QStringLiteral("hw:2")));
        core.m_playback->play(QUrl::fromLocalFile(audioPath));
        QTRY_COMPARE_WITH_TIMEOUT(core.m_playback->state(), PlaybackBackend::State::Playing, 5000);
        graph.cards.clear();
        core.directDevices()->invalidate();
        core.m_playback->play(QUrl::fromLocalFile(audioPath));
        QCOMPARE(core.m_playback->state(), PlaybackBackend::State::Buffering);
        core.m_playback->stop();
    }

    // The saved output applies before any window exists (a tray start, an
    // early IPC play); the window then loads the same profile.
    void savedOutputAppliesBeforeTheWindow()
    {
        FakeAudioGraph graph;
        graph.cards = {{42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A"), false, false}};
        {
            AppCore core;
            MainWindow window(&core);
            window.m_playbackProfile = directProfile(QStringLiteral("alsa_card.a"), QStringLiteral("hw:2"));
            window.savePlaybackProfile();
        }

        {
            AppCore core;
            QCOMPARE(core.m_playback->outputStatus().route, OutputStatus::Route::Direct);
            {
                MainWindow window(&core);
                QCOMPARE(window.m_playbackProfile.device, QStringLiteral("hw:3"));
            }
            PlaybackProfile shared;
            shared.sharedEndpoint = QStringLiteral("desk_dac");
            core.m_database->setSetting(QStringLiteral("playback.profile"), playbackProfileToJson(shared));
        }
        AppCore core;
        QCOMPARE(core.m_playback->outputStatus().preferredEndpoint, QStringLiteral("desk_dac"));
        core.m_database->setSetting(QStringLiteral("playback.profile"), playbackProfileToJson(PlaybackProfile{}));
    }

    // Starting playback straight into a wait for the output must leave the
    // queue it was started from intact.
    void waitingStartKeepsTheQueue()
    {
        FakeAudioGraph graph;
        QTemporaryDir audioRoot;
        QVERIFY(audioRoot.isValid());
        QJsonArray paths;
        for (const char *name : {"one.wav", "two.wav", "three.wav"}) {
            const QString path = audioRoot.filePath(QString::fromLatin1(name));
            QVERIFY(writeSilentWav(path));
            paths.append(path);
        }
        AppCore core;
        MainWindow window(&core);
        window.m_playbackProfile = directProfile(QStringLiteral("alsa_card.a"), QStringLiteral("hw:2"));
        window.m_playback->setProfile(window.m_playbackProfile);
        const QJsonObject reply = core.handleIpcCommand(
            QStringLiteral("enqueue"), QJsonObject{{QStringLiteral("paths"), paths}, {QStringLiteral("play"), true}});
        QCOMPARE(window.m_playback->state(), PlaybackBackend::State::Buffering);
        QCOMPARE(core.m_player->queue().size(), 3);
        QTest::qWait(300);
        QCOMPARE(core.m_player->queue().size(), 3);
        QCOMPARE(core.m_player->queueIndex(), 0);
        window.m_playback->stop();
    }

    // A mixer choice is saved whether or not a window exists: before the
    // first window, after the window was released, and it is what a
    // recreated window and a restarted app load.
    void mixerChoiceIsSavedWithoutAWindow()
    {
        const auto savedEndpoint = [](AppCore &core) {
            return QJsonDocument::fromJson(core.m_database->setting(QStringLiteral("playback.profile")).toUtf8())
                .object().value(QStringLiteral("sharedEndpoint")).toString();
        };
        {
            AppCore core;
            PlaybackProfile profile;
            profile.sharedEndpoint = QStringLiteral("desk_dac");
            profile.releaseSinkOnPause = false;
            QVERIFY(core.saveActivePlaybackProfile(profile));

            emit core.m_playback->sharedEndpointChosenExternally(QStringLiteral("virtual_mix"),
                                                                  QStringLiteral("Virtual mix"));
            QCOMPARE(savedEndpoint(core), QStringLiteral("virtual_mix"));
            QCOMPARE(playbackProfileFromJson(core.m_database->setting(QStringLiteral("playback.profile")))
                         .releaseSinkOnPause, false);

            {
                MainWindow window(&core);
                QCOMPARE(window.m_playbackProfile.sharedEndpoint, QStringLiteral("virtual_mix"));
            }
            // The window is gone; playback goes on and another move happens.
            emit core.m_playback->sharedEndpointChosenExternally(QStringLiteral("headphones"),
                                                                  QStringLiteral("Headphones"));
            QCOMPARE(savedEndpoint(core), QStringLiteral("headphones"));
            MainWindow recreated(&core);
            QCOMPARE(recreated.m_playbackProfile.sharedEndpoint, QStringLiteral("headphones"));
            QCOMPARE(recreated.m_playbackProfile.sharedEndpointLabel, QStringLiteral("Headphones"));

            // With a window, its copy follows too.
            emit core.m_playback->sharedEndpointChosenExternally(QStringLiteral("desk_dac"),
                                                                  QStringLiteral("Desk DAC"));
            QCOMPARE(recreated.m_playbackProfile.sharedEndpoint, QStringLiteral("desk_dac"));
            QCOMPARE(savedEndpoint(core), QStringLiteral("desk_dac"));
        }
        AppCore restarted;
        QCOMPARE(restarted.m_playback->outputStatus().preferredEndpoint, QStringLiteral("desk_dac"));
        QVERIFY(restarted.saveActivePlaybackProfile(PlaybackProfile{}));
    }

    void outputChangeWhileWaitingResumesHeldTrack_data()
    {
        QTest::addColumn<bool>("pausedWait");
        QTest::newRow("waiting to play") << false;
        QTest::newRow("paused while waiting") << true;
    }

    // Choosing another output while playback waits for a missing one picks
    // up the held track at its held position, playing or paused as it was.
    void outputChangeWhileWaitingResumesHeldTrack()
    {
        QFETCH(bool, pausedWait);
        FakeAudioGraph graph;
        graph.cards = {{42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A"), false, false}};
        QTemporaryDir audioRoot;
        QVERIFY(audioRoot.isValid());
        const QString audioPath = audioRoot.filePath(QStringLiteral("held.wav"));
        QVERIFY(writeSilentWav(audioPath, 20));

        AppCore core;
        MainWindow window(&core);
        window.m_playbackProfile = directProfile(QStringLiteral("alsa_card.a"), QStringLiteral("hw:3"));
        window.m_playback->setProfile(window.m_playbackProfile);
        Track track;
        track.path = audioPath;
        track.durationMs = 20'000;
        window.m_player->resetQueue({track}, 0);
        window.m_player->playAt(0);
        QTRY_COMPARE_WITH_TIMEOUT(window.m_playback->state(), PlaybackBackend::State::Playing, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(window.m_playback->position() >= 1500, 8000);

        // The card goes away during a pause; resuming waits for it.
        window.m_playback->pause();
        graph.cards.clear();
        core.directDevices()->invalidate();
        window.m_playback->resume();
        QCOMPARE(window.m_playback->state(), PlaybackBackend::State::Buffering);
        const qint64 held = window.m_playback->position();
        QVERIFY2(held >= 1500, qPrintable(QString::number(held)));
        if (pausedWait) {
            window.m_playback->pause();
            QCOMPARE(window.m_playback->state(), PlaybackBackend::State::Paused);
        }

        window.applyProfileTransition(window.m_playbackProfile, PlaybackProfile{});
        const PlaybackBackend::State expected = pausedWait ? PlaybackBackend::State::Paused
                                                           : PlaybackBackend::State::Playing;
        QTRY_COMPARE_WITH_TIMEOUT(window.m_playback->state(), expected, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(window.m_playback->position() >= held - 300, 5000);
        QCOMPARE(window.m_player->currentTrack().path, audioPath);
        QCOMPARE(window.m_playback->outputStatus().route, OutputStatus::Route::System);
        window.m_playback->stop();
    }

    void delayedRestoreBelongsToItsStart_data()
    {
        QTest::addColumn<QString>("action");
        QTest::newRow("manual next") << QStringLiteral("next");
        QTest::newRow("newer output change") << QStringLiteral("output");
        QTest::newRow("user seek") << QStringLiteral("seek");
        QTest::newRow("user pause") << QStringLiteral("pause");
    }

    // An output change restarts the track and, after a settle delay, seeks it
    // back to where it was. Whatever the user (or a newer output change) does
    // in that delay must not have the old position forced onto it; a pause
    // keeps the restored position.
    void delayedRestoreBelongsToItsStart()
    {
        QFETCH(QString, action);
        QTemporaryDir audioRoot;
        QVERIFY(audioRoot.isValid());
        QVector<Track> tracks;
        for (const char *name : {"first.wav", "second.wav"}) {
            Track track;
            track.path = audioRoot.filePath(QString::fromLatin1(name));
            track.durationMs = 20'000;
            QVERIFY(writeSilentWav(track.path, 20));
            tracks.append(track);
        }
        AppCore core;
        MainWindow window(&core);
        window.m_player->resetQueue(tracks, 0);

        // As an output change does: restart the track, then restore 5 s.
        window.applyOutputProfile(PlaybackProfile{}, QString(), -1, 0, 5'000, true, true);
        QTest::qWait(150);
        if (action == QStringLiteral("next")) {
            window.m_player->next();
        } else if (action == QStringLiteral("output")) {
            // The newer change restarts from the top: nothing may seek it.
            window.applyOutputProfile(PlaybackProfile{}, QString(), -1, 0, 0, true, true);
        } else if (action == QStringLiteral("seek")) {
            window.m_playback->seek(1'000);
        } else {
            window.m_playback->pause();
        }
        QTest::qWait(1'000);

        if (action == QStringLiteral("next")) {
            QCOMPARE(window.m_player->queueIndex(), 1);
            QVERIFY2(window.m_playback->position() < 4'000, qPrintable(QString::number(window.m_playback->position())));
            QVERIFY(core.mpris()->positionUsec() < 4'000'000);
        } else if (action == QStringLiteral("pause")) {
            QCOMPARE(window.m_playback->state(), PlaybackBackend::State::Paused);
            QVERIFY2(window.m_playback->position() >= 4'900, qPrintable(QString::number(window.m_playback->position())));
        } else {
            QCOMPARE(window.m_player->queueIndex(), 0);
            QVERIFY2(window.m_playback->position() < 4'000, qPrintable(QString::number(window.m_playback->position())));
        }
        window.m_playback->stop();
    }

    void stopAfterTriggerCancelsDelayedResume()
    {
        QTemporaryDir audioRoot;
        QVERIFY(audioRoot.isValid());
        const QString audioPath = audioRoot.filePath(QStringLiteral("resume-race.wav"));
        QVERIFY(writeSilentWav(audioPath));

        AppCore core;
        MainWindow window(&core);
        Track track;
        track.path = audioPath;
        track.durationMs = 120'000;
        window.m_player->resetQueue({track}, 0);
        QSignalSpy playEvents(core.playEventRecorder(), &PlayEventRecorder::playEventReady);

        window.resumePlaybackAt(0, 5'000, /*playing=*/false, /*settleDelayMs=*/100);
        window.m_playback->stop();
        const QString savedPlaybackState = QStringLiteral("sentinel");
        window.m_state->setSetting(QStringLiteral("playback.state"), savedPlaybackState);
        core.mpris()->setPositionMs(777);
        const QString elapsed = window.m_playerBar->m_elapsed->text();

        emit core.player()->stopAfterTriggered();
        QTest::qWait(150);

        QCOMPARE(core.mpris()->positionUsec(), qlonglong{777'000});
        QCOMPARE(window.m_playerBar->m_elapsed->text(), elapsed);
        QCOMPARE(window.m_state->setting(QStringLiteral("playback.state")), savedPlaybackState);
        core.playEventRecorder()->flushSessionEnd();
        QCOMPARE(playEvents.count(), 0);
    }

    void manualStopRoutesDisarmStopAfter()
    {
        AppCore core;
        MainWindow window(&core);
        const auto arm = [&core]() {
            core.player()->armStopAfterCompletions(3);
            QCOMPARE(core.player()->stopAfterStatus().mode, PlayerCore::StopAfterMode::NaturalCompletions);
        };

        arm();
        emit core.mpris()->stopRequested();
        QCOMPARE(core.player()->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);

        arm();
        emit window.m_playerBar->stopRequested();
        QCOMPARE(core.player()->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);

        arm();
        QLocalSocket socket;
        socket.connectToServer(core.ipc()->serverPath());
        QVERIFY2(socket.waitForConnected(1000), qPrintable(socket.errorString()));
        socket.write(QJsonDocument(QJsonObject{{QStringLiteral("command"), QStringLiteral("stop")}})
                         .toJson(QJsonDocument::Compact) + '\n');
        QVERIFY(socket.waitForBytesWritten(1000));
        QTRY_VERIFY_WITH_TIMEOUT(socket.bytesAvailable() > 0, 1000);
        const QJsonObject reply = QJsonDocument::fromJson(socket.readLine()).object();
        QVERIFY(reply.value(QStringLiteral("ok")).toBool());
        QCOMPARE(core.player()->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);

        if (auto *tray = core.findChild<QSystemTrayIcon *>(); tray != nullptr
            && tray->contextMenu() != nullptr) {
            QAction *stop = nullptr;
            for (QAction *action : tray->contextMenu()->actions()) {
                if (action->text() == QStringLiteral("Stop")) {
                    stop = action;
                    break;
                }
            }
            QVERIFY(stop != nullptr);
            arm();
            stop->trigger();
            QCOMPARE(core.player()->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
        }
    }

    void stopAfterDoesNotEnterSavedQueueOrPlaybackJson()
    {
        AppCore core;
        MainWindow window(&core);
        Track track;
        track.path = QStringLiteral("/temporary/stop-after.wav");
        track.title = QStringLiteral("Stop after test");
        window.m_player->resetQueue({track}, 0);
        window.m_player->armStopAfterCompletions(3);
        window.saveQueueState();
        window.savePlaybackState(true);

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
        AppCore core;
        MainWindow window(&core);
        const QVector<Track> tracks = syntheticQueueTracks(3);
        window.m_player->resetQueue(tracks, 0);
        window.saveQueueState();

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
        window.saveQueueState();
        QCOMPARE(window.m_state->setting(QStringLiteral("queue.state")), sentinel);
        cursor = storedJsonObject(*window.m_state, QStringLiteral("queue.cursor"));
        QCOMPARE(cursor.value(QStringLiteral("queueId")).toString(), queueId);
        QCOMPARE(cursor.value(QStringLiteral("index")).toInt(-1), 2);
        QCOMPARE(cursor.value(QStringLiteral("playNextInsertIndex")).toInt(-1), 3);
    }

    void structuralQueueChangesRewriteQueueState()
    {
        AppCore core;
        MainWindow window(&core);
        const QVector<Track> tracks = syntheticQueueTracks(3);
        window.m_player->resetQueue(tracks, 0);
        window.saveQueueState();
        const QString queueId = window.m_queueSnapshotStore->queueId();
        const QString sentinel = QStringLiteral("{\"sentinel\":true}");

        QVERIFY(window.m_state->setSetting(QStringLiteral("queue.state"), sentinel));
        window.m_player->appendTracks(syntheticQueueTracks(4).mid(3));
        window.saveQueueState();
        QJsonObject structure = storedJsonObject(*window.m_state, QStringLiteral("queue.state"));
        QCOMPARE(structure.value(QStringLiteral("tracks")).toArray().size(), 4);
        QCOMPARE(structure.value(QStringLiteral("queueId")).toString(), queueId);

        QVERIFY(window.m_state->setSetting(QStringLiteral("queue.state"), sentinel));
        window.m_player->updateTrackRating(tracks.at(1).path, 80, true);
        window.saveQueueState();
        structure = storedJsonObject(*window.m_state, QStringLiteral("queue.state"));
        const QJsonObject rated = structure.value(QStringLiteral("tracks")).toArray().at(1).toObject();
        QCOMPARE(rated.value(QStringLiteral("path")).toString(), tracks.at(1).path);
        QCOMPARE(rated.value(QStringLiteral("effectiveRating0To100")).toInt(-1), 80);
        QVERIFY(rated.value(QStringLiteral("hasUserRating")).toBool(false));

        QVERIFY(window.m_state->setSetting(QStringLiteral("queue.state"), sentinel));
        window.m_queueSnapshotStore->markQueueAsSpontaneous();
        window.saveQueueState();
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
            AppCore core;
            MainWindow window(&core);
            window.m_player->resetQueue(tracks, 1, 3);
            window.saveQueueState();
            queueId = window.m_queueSnapshotStore->queueId();
            QVERIFY(!queueId.isEmpty());
        }
        {
            AppCore core;
            MainWindow window(&core);
            QCOMPARE(trackPaths(window.m_player->queue()), trackPaths(tracks));
            QCOMPARE(window.m_queueSnapshotStore->queueId(), queueId);
            QCOMPARE(window.m_player->queueIndex(), 1);
            QCOMPARE(window.m_player->playNextInsertIndex(), 3);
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
            }
            AppCore core;
            MainWindow window(&core);
            QCOMPARE(window.m_player->queueIndex(), 2);
            QCOMPARE(window.m_player->playNextInsertIndex(), 4);
        }
        {
            {
                SettingsStore state(QDir(AppPaths::stateDir()).filePath(QStringLiteral("state.sqlite")));
                const QJsonObject staleCursor{{QStringLiteral("queueId"), queueId},
                                              {QStringLiteral("index"), 40},
                                              {QStringLiteral("playNextInsertIndex"), 41}};
                QVERIFY(state.setSetting(QStringLiteral("queue.cursor"),
                                                    QString::fromUtf8(QJsonDocument(staleCursor).toJson(QJsonDocument::Compact))));
            }
            AppCore core;
            MainWindow window(&core);
            QCOMPARE(window.m_player->queueIndex(), 3);
            QCOMPARE(window.m_player->playNextInsertIndex(), 4);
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
            AppCore fixture;
            QVERIFY2(fixture.database()->upsertTrack(current), qPrintable(fixture.database()->lastError()));
            QVERIFY2(fixture.database()->upsertTrack(target), qPrintable(fixture.database()->lastError()));
            fixture.player()->resetQueue({current}, 0, 1);
            fixture.queueSession()->saveQueueState();
            fixture.player()->setRadioShufflePercent(100);
            fixture.player()->setShuffleMode(ShuffleMode::Radio);
        }
        AppCore core;
        MainWindow window(&core);
        QCOMPARE(core.player()->currentTrack().path, current.path);

        core.player()->next();

        QCOMPARE(core.player()->currentTrack().path, target.path);
        QVERIFY2(core.radioPickReason(target.path).contains(QStringLiteral("genre")),
                 qPrintable(core.radioPickReason(target.path)));
    }

    void radioAnchorModePersistsAndMenuActionsAreExclusive()
    {
        AppCore core;
        core.database()->setSetting(QStringLiteral("radio.anchorMode"), QStringLiteral("invalid"));
        QCOMPARE(core.radioAnchorMode(), QStringLiteral("pinned"));
        core.setRadioAnchorMode(QStringLiteral("drift"));
        QCOMPARE(core.radioAnchorMode(), QStringLiteral("drift"));
        QCOMPARE(core.database()->setting(QStringLiteral("radio.anchorMode")), QStringLiteral("drift"));

        MainWindow window(&core);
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

        AppCore core;
        QVERIFY2(core.database()->upsertTrack(libraryTrack), qPrintable(core.database()->lastError()));
        MainWindow window(&core);
        Track sentinel;
        sentinel.path = QStringLiteral("/sentinel.wav");
        window.m_player->resetQueue({sentinel}, 0);
        window.startRadioFromSeeds({missingPath, libraryPath, libraryPath});

        QCOMPARE(window.m_player->queue().first().path, libraryPath);
        QVERIFY(core.player()->radioActive());
        const QJsonArray radioBacklog = window.loadQueueSnapshotsRoot()
            .value(QStringLiteral("radioBacklog")).toArray();
        QCOMPARE(radioBacklog.size(), 1);
        QCOMPARE(radioBacklog.first().toObject().value(QStringLiteral("tracks")).toArray()
                     .first().toObject().value(QStringLiteral("path")).toString(), sentinel.path);

        core.stopRadio();
        window.m_player->resetQueue({sentinel}, 0);
        const int backlogBeforeMissing = window.loadQueueSnapshotsRoot()
            .value(QStringLiteral("radioBacklog")).toArray().size();
        window.startRadioFromSeeds({missingPath, libraryRoot.filePath(QStringLiteral("also-missing.wav"))});
        QCOMPARE(window.statusBar()->currentMessage(),
                 QStringLiteral("Start Radio: none of these tracks are in the library"));
        window.startRadioFromSeeds({missingPath});
        QCOMPARE(window.statusBar()->currentMessage(),
                 QStringLiteral("Start Radio: that track is not in the library"));
        QCOMPARE(window.m_player->queue().first().path, sentinel.path);
        QVERIFY(!core.player()->radioActive());
        QCOMPARE(window.loadQueueSnapshotsRoot().value(QStringLiteral("radioBacklog")).toArray().size(),
                 backlogBeforeMissing);
    }

    void fileExplorerRadioKeepsResolvableMixedSelection()
    {
        Track unresolved;
        unresolved.path = QStringLiteral("/free-roam/a-unresolved.wav");
        unresolved.filename = QStringLiteral("a-unresolved.wav");
        Track libraryTrack;
        libraryTrack.path = QStringLiteral("/library/b-library.wav");
        libraryTrack.filename = QStringLiteral("b-library.wav");

        FileExplorerView view;
        view.setTrackResolver([libraryTrack](const QString &path) {
            return path == libraryTrack.path ? libraryTrack : Track{};
        });
        view.setLibraryEntries({}, {unresolved, libraryTrack});
        view.resize(640, 260);
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        auto *tree = view.findChild<QTreeWidget *>();
        QVERIFY(tree != nullptr);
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

        AppCore core;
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

        AppCore core;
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

        AppCore core;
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

        AppCore core;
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
        AppCore core;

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

        AppCore core;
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
        // The pick's file is deliberately absent, so playback of it never
        // starts and no track-start save follows to paper over the order the
        // provider itself writes in.

        AppCore core;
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

        core.player()->next();
        QTRY_VERIFY_WITH_TIMEOUT(core.player()->queue().size() == 2, 10000);
        QCOMPARE(core.player()->queue().last().path, candidateTrack.path);

        const QJsonObject saved = QJsonDocument::fromJson(
            core.settings()->setting(QStringLiteral("radio.session.state")).toUtf8()).object();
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
        AppCore core;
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
            AppCore core;
            QVERIFY2(core.database()->upsertTrack(first), qPrintable(core.database()->lastError()));
            QVERIFY2(core.database()->upsertTrack(second), qPrintable(core.database()->lastError()));
            QVERIFY2(core.database()->upsertTrack(rockCandidate), qPrintable(core.database()->lastError()));
            QVERIFY2(core.database()->upsertTrack(jazzCandidate), qPrintable(core.database()->lastError()));
            core.database()->setSetting(QStringLiteral("radio.batchSize"), QStringLiteral("3"));
            core.setRadioAnchorMode(QStringLiteral("drift"));
            MainWindow window(&core);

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
            core.player()->setRadioActive(false);
            core.player()->setRadioProvider({});
            core.player()->stop();
        }

        AppCore restored;
        restored.showWindow();
        QTRY_VERIFY_WITH_TIMEOUT(restored.player()->radioActive(), 5000);
        QCOMPARE(restored.player()->queue().first().path, first.path);
        const QJsonObject restoredState = QJsonDocument::fromJson(
            restored.settings()->setting(QStringLiteral("radio.session.state")).toUtf8()).object();
        QCOMPARE(restoredState.value(QStringLiteral("anchorMode")).toString(), QStringLiteral("drift"));
        QCOMPARE(restoredState.value(QStringLiteral("seedPaths")).toArray(), (QJsonArray{first.path, second.path}));
        restored.player()->setRadioActive(false);
        restored.player()->setRadioProvider({});
        restored.player()->stop();
        restored.releaseWindow();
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
        AppCore core;
        MainWindow window(&core);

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

    void radioSnapshotsAreTaggedAndLabeled()
    {
        AppCore core;
        MainWindow window(&core);
        window.m_state->removeSetting(QStringLiteral("queue.snapshots"));

        Track track;
        track.path = QStringLiteral("/music/radio-seed.flac");
        track.title = QStringLiteral("Radio Seed");
        track.artistName = QStringLiteral("Artist");
        window.m_player->resetQueue({track}, 0);
        window.markQueueAsSpontaneous(QStringLiteral("queue:radio-test"));

        window.snapshotCurrentQueueAsPrevious(QStringLiteral("radio"));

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
        AppCore core;
        MainWindow window(&core);
        window.m_state->removeSetting(QStringLiteral("queue.snapshots"));
        window.m_state->setSetting(QStringLiteral("queue.savedQueueUnlimited"), QStringLiteral("0"));
        window.m_state->setSetting(QStringLiteral("queue.radioSavedQueueUnlimited"), QStringLiteral("0"));

        for (int i = 0; i < 17; ++i) {
            Track track;
            track.path = QStringLiteral("/music/regular-%1.flac").arg(i);
            track.title = QStringLiteral("Regular %1").arg(i);
            track.artistName = QStringLiteral("Artist");
            window.m_player->resetQueue({track}, 0);
            window.markQueueAsSpontaneous(QStringLiteral("queue:regular-%1").arg(i));
            window.snapshotCurrentQueueAsPrevious();
        }
        for (int i = 0; i < 17; ++i) {
            Track track;
            track.path = QStringLiteral("/music/radio-%1.flac").arg(i);
            track.title = QStringLiteral("Radio %1").arg(i);
            track.artistName = QStringLiteral("Artist");
            window.m_player->resetQueue({track}, 0);
            window.markQueueAsSpontaneous(QStringLiteral("queue:radio-%1").arg(i));
            window.snapshotCurrentQueueAsPrevious(QStringLiteral("radio"));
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
        AppCore core;
        MainWindow window(&core);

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
        window.markQueueAsSpontaneous(QStringLiteral("queue:saved-add"));
        const QJsonObject savedSnapshot = window.queueSnapshotObject(QStringLiteral("saved queue"));
        QJsonObject snapshotRoot = window.loadQueueSnapshotsRoot();
        QJsonArray savedQueues = snapshotRoot.value(QStringLiteral("saved")).toArray();
        savedQueues.append(savedSnapshot);
        snapshotRoot.insert(QStringLiteral("saved"), savedQueues);
        window.saveQueueSnapshotsRoot(snapshotRoot);
        const QString savedId = savedSnapshot.value(QStringLiteral("id")).toString();
        QVERIFY(!savedId.isEmpty());

        window.m_player->resetQueue({current, radioPickOne, radioPickTwo}, 0, 1);
        QCOMPARE(window.m_player->queueIndex(), 0);
        window.m_player->setRadioActive(true);
        QVERIFY(window.m_player->radioActive());

        window.enqueueTracksFromMenu({firstAddOne, firstAddTwo}, QueueAddMode::Append, false);
        QCOMPARE(queuePaths(), (QStringList{
            current.path, firstAddOne.path, firstAddTwo.path, radioPickOne.path, radioPickTwo.path,
        }));
        QCOMPARE(window.m_player->playNextInsertIndex(), 3);

        window.enqueueTracksFromMenu({secondAddOne, secondAddTwo}, QueueAddMode::Append, false);
        QCOMPARE(queuePaths(), (QStringList{
            current.path, firstAddOne.path, firstAddTwo.path,
            secondAddOne.path, secondAddTwo.path, radioPickOne.path, radioPickTwo.path,
        }));
        QCOMPARE(window.m_player->playNextInsertIndex(), 5);

        window.addQueueSnapshotByIdToQueue(savedId);
        QCOMPARE(queuePaths(), (QStringList{
            current.path, firstAddOne.path, firstAddTwo.path,
            secondAddOne.path, secondAddTwo.path, savedAddOne.path, savedAddTwo.path,
            radioPickOne.path, radioPickTwo.path,
        }));
        QCOMPARE(window.m_player->playNextInsertIndex(), 7);

        window.m_player->setRadioActive(false);
        QVERIFY(!window.m_player->radioActive());
        window.enqueueTracksFromMenu({regularAdd}, QueueAddMode::Append, false);
        QCOMPARE(queuePaths(), (QStringList{
            current.path, firstAddOne.path, firstAddTwo.path,
            secondAddOne.path, secondAddTwo.path, savedAddOne.path, savedAddTwo.path,
            radioPickOne.path, radioPickTwo.path, regularAdd.path,
        }));
    }

    void unlimitedSavedQueueTogglesDisableTrimming()
    {
        AppCore core;
        MainWindow window(&core);
        window.m_state->removeSetting(QStringLiteral("queue.snapshots"));
        window.m_state->setSetting(QStringLiteral("queue.savedQueueUnlimited"), QStringLiteral("1"));
        window.m_state->setSetting(QStringLiteral("queue.radioSavedQueueUnlimited"), QStringLiteral("1"));

        for (int i = 0; i < 17; ++i) {
            Track regularTrack;
            regularTrack.path = QStringLiteral("/music/unlimited-regular-%1.flac").arg(i);
            regularTrack.title = QStringLiteral("Unlimited Regular %1").arg(i);
            regularTrack.artistName = QStringLiteral("Artist");
            window.m_player->resetQueue({regularTrack}, 0);
            window.markQueueAsSpontaneous(QStringLiteral("queue:unlimited-regular-%1").arg(i));
            window.snapshotCurrentQueueAsPrevious();

            Track radioTrack;
            radioTrack.path = QStringLiteral("/music/unlimited-radio-%1.flac").arg(i);
            radioTrack.title = QStringLiteral("Unlimited Radio %1").arg(i);
            radioTrack.artistName = QStringLiteral("Artist");
            window.m_player->resetQueue({radioTrack}, 0);
            window.markQueueAsSpontaneous(QStringLiteral("queue:unlimited-radio-%1").arg(i));
            window.snapshotCurrentQueueAsPrevious(QStringLiteral("radio"));
        }

        const QJsonObject root = window.loadQueueSnapshotsRoot();
        QCOMPARE(root.value(QStringLiteral("backlog")).toArray().size(), 17);
        QCOMPARE(root.value(QStringLiteral("radioBacklog")).toArray().size(), 17);
    }

    void legacyRadioSnapshotsMoveOutOfRegularBacklog()
    {
        AppCore core;
        MainWindow window(&core);
        window.m_state->removeSetting(QStringLiteral("queue.snapshots"));

        Track radioTrack;
        radioTrack.path = QStringLiteral("/music/legacy-radio.flac");
        radioTrack.title = QStringLiteral("Legacy Radio");
        radioTrack.artistName = QStringLiteral("Artist");
        window.m_player->resetQueue({radioTrack}, 0);
        window.markQueueAsSpontaneous(QStringLiteral("queue:legacy-radio"));
        const QJsonObject legacyRadio = window.queueSnapshotObject(QString(), QStringLiteral("radio"));

        Track regularTrack;
        regularTrack.path = QStringLiteral("/music/legacy-regular.flac");
        regularTrack.title = QStringLiteral("Legacy Regular");
        regularTrack.artistName = QStringLiteral("Artist");
        window.m_player->resetQueue({regularTrack}, 0);
        window.markQueueAsSpontaneous(QStringLiteral("queue:legacy-regular"));
        const QJsonObject legacyRegular = window.queueSnapshotObject(QString());

        QJsonArray legacyBacklog;
        legacyBacklog.append(legacyRadio);
        legacyBacklog.append(legacyRegular);
        QJsonObject legacyRoot;
        legacyRoot.insert(QStringLiteral("backlog"), legacyBacklog);
        window.saveQueueSnapshotsRoot(legacyRoot);

        Track newRegularTrack;
        newRegularTrack.path = QStringLiteral("/music/new-regular.flac");
        newRegularTrack.title = QStringLiteral("New Regular");
        newRegularTrack.artistName = QStringLiteral("Artist");
        window.m_player->resetQueue({newRegularTrack}, 0);
        window.markQueueAsSpontaneous(QStringLiteral("queue:new-regular"));
        window.snapshotCurrentQueueAsPrevious();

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
        AppCore core;
        MainWindow window(&core);
        window.m_state->removeSetting(QStringLiteral("queue.snapshots"));

        Track track;
        track.path = QStringLiteral("/music/legacy.flac");
        track.title = QStringLiteral("Legacy");
        track.artistName = QStringLiteral("Artist");
        window.m_player->resetQueue({track}, 0);
        window.markQueueAsSpontaneous(QStringLiteral("queue:legacy-test"));

        QJsonObject snapshot = window.queueSnapshotObject(QString());
        snapshot.insert(QStringLiteral("id"), QStringLiteral("queue:legacy-test"));
        snapshot.insert(QStringLiteral("savedAt"), 1'234'567'890);
        QJsonArray backlog;
        backlog.append(snapshot);
        QJsonObject root;
        root.insert(QStringLiteral("backlog"), backlog);
        window.saveQueueSnapshotsRoot(root);

        const QVector<SavedQueuePlaylistEntry> entries = window.savedQueuePlaylistEntries();
        QCOMPARE(entries.size(), 1);
        QCOMPARE(entries.at(0).name, QStringLiteral("saved queue 1"));
    }

    void musicExplorerKeepsMainPanelNavigationActive()
    {
        AppCore core;
        MainWindow window(&core);
        window.resize(900, 640);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        window.m_artistSidebar->setArtists({
            {.name = QStringLiteral("Artist One"), .albumCount = 1},
            {.name = QStringLiteral("Artist Two"), .albumCount = 1},
        });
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
        AppCore core;
        MainWindow window(&core);
        window.m_state->setSetting(QStringLiteral("queueScreen.keyBindingOverrides"),
                                   QStringLiteral(R"({"move_item_down":["Ctrl+J"]})"));
        const QVector<Track> tracks = syntheticQueueTracks(3);
        window.m_player->resetQueue(tracks);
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
        QCOMPARE(window.m_player->queue().at(1).path, tracks.at(0).path);
        QTest::keyClick(view, Qt::Key_N, Qt::ShiftModifier);
        QCOMPARE(window.m_player->queue().at(1).path, tracks.at(0).path);
    }

    void sidebarQueueShiftNAndShiftPReorderTheQueue()
    {
        AppCore core;
        MainWindow window(&core);
        window.resize(900, 640);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        const QVector<Track> tracks = syntheticQueueTracks(3);
        window.m_player->resetQueue(tracks);
        window.syncQueueState();
        window.switchMainView(MainView::LibraryPanels);

        window.m_panelSearch->setActivePanel(MainPanelId::Queue, true);
        QWidget *queue = window.m_rightSidebar->queueNavigationWidget();
        QVERIFY(queue->hasFocus());
        window.m_rightSidebar->setQueueCurrentRow(1);

        QTest::keyClick(queue, Qt::Key_N, Qt::ShiftModifier);
        QCOMPARE(window.m_player->queue().at(2).path, tracks.at(1).path);
        QCOMPARE(window.m_rightSidebar->queueCurrentRow(), 2);

        QTest::keyClick(queue, Qt::Key_P, Qt::ShiftModifier);
        QTest::keyClick(queue, Qt::Key_P, Qt::ShiftModifier);
        QCOMPARE(window.m_player->queue().at(0).path, tracks.at(1).path);
        QCOMPARE(window.m_rightSidebar->queueCurrentRow(), 0);
    }

    void musicExplorerHCollapsesTracksBeforeMovingPanels()
    {
        AppCore core;
        MainWindow window(&core);
        window.resize(900, 640);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        window.switchMainView(MainView::LibraryMusicExplorer);
        QVERIFY(window.m_musicExplorerView != nullptr);
        window.m_musicExplorerView->setTrackProvider([](const Album &album) {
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
            return tracks;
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
        AppCore core;
        MainWindow window(&core);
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

private:
    QTemporaryDir m_stateRoot{navigationStateTemplate()};
};

QTEST_MAIN(MainWindowNavigationTest)
#include "test_main_window_navigation.moc"
