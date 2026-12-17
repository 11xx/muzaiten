#include <sstream>

#include "app/AppCore.h"
#include "app/AppPaths.h"
#include "db/Database.h"
#include "db/SettingsMirror.h"
#include "db/SettingsStore.h"
#include "ipc/IpcServer.h"
#include "mpris/MprisService.h"
#include "playback/DirectDeviceResolver.h"
#include "playback/PlaybackProfileJson.h"
#include "player/PlayerCore.h"
#include "runtime/PlaybackStateKeeper.h"
#include "runtime/QueueSession.h"
#include "scrobble/PlayEventRecorder.h"

#define private public
#include "runtime/OutputController.h"
#include "ui/MainWindow.h"
#include "ui/PlayerBar.h"
#undef private

#include "AudioDeviceFixtures.h"
#include "NavigationFixture.h"

#include <QAction>
#include <QApplication>
#include <QDataStream>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLocalSocket>
#include <QMenu>
#include <QPointer>
#include <QPushButton>
#include <QScopeGuard>
#include <QSemaphore>
#include <QSignalSpy>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QStatusBar>
#include <QSystemTrayIcon>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>

namespace {

QJsonObject ipcRequest(AppCore &core, const QString &command, const QJsonObject &args = {})
{
    QLocalSocket socket;
    QEventLoop loop;
    QTimer deadline;
    deadline.setSingleShot(true);
    deadline.setInterval(1000);
    QObject::connect(&socket, &QLocalSocket::connected, &loop, [&] {
        socket.write(QJsonDocument(QJsonObject{{QStringLiteral("command"), command},
                                              {QStringLiteral("args"), args}})
                         .toJson(QJsonDocument::Compact) + '\n');
    });
    QObject::connect(&socket, &QLocalSocket::readyRead, &loop, [&] {
        if (socket.canReadLine()) loop.quit();
    });
    QObject::connect(&socket, &QLocalSocket::errorOccurred, &loop, &QEventLoop::quit);
    QObject::connect(&deadline, &QTimer::timeout, &loop, &QEventLoop::quit);
    socket.connectToServer(core.ipc()->serverPath());
    deadline.start();
    loop.exec();
    return QJsonDocument::fromJson(socket.readLine()).object();
}

bool writeSilentWav(const QString &path, quint32 seconds = 1)
{
    constexpr quint32 sampleRate = 8000;
    constexpr quint16 channels = 1;
    constexpr quint16 bitsPerSample = 16;
    const quint32 dataBytes = sampleRate * seconds * channels * (bitsPerSample / 8);
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) return false;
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
    for (quint32 sample = 0; sample < sampleRate * seconds; ++sample) out << qint16{0};
    return out.status() == QDataStream::Ok;
}

PlaybackProfile directProfile(const QString &id, const QString &hw)
{
    PlaybackProfile profile;
    profile.mode = QStringLiteral("bit-perfect");
    profile.sink = QStringLiteral("alsa");
    profile.device = hw;
    profile.deviceId = id;
    profile.deviceLabel = QStringLiteral("Card A");
    profile.softwareVolume = false;
    profile.releaseSinkOnPause = true;
    return profile;
}

QString outputStateTemplate()
{
    const QString evidenceRoot = qEnvironmentVariable("MUZAITEN_TEST_EVIDENCE_DIR");
    return QDir(evidenceRoot.isEmpty() ? QDir::tempPath() : evidenceRoot)
        .filePath(QStringLiteral("output-navigation-XXXXXX"));
}

// Policy tests need deterministic native-DSD support without decoding a DSD file.
class DsdPlayback final : public PlaybackBackend {
public:
    void setProfile(const PlaybackProfile &profile) override { m_profile = profile; noteTransportRequest(); emit outputStatusChanged(); }
    void play(const QUrl &url) override { noteTransportRequest(); m_source = url; setState(State::Playing); }
    void loadPaused(const QUrl &url) override { noteTransportRequest(); m_source = url; setState(State::Paused); }
    void prepareNext(const QUrl &) override {}
    void pause() override { setState(State::Paused); }
    void resume() override { setState(State::Playing); }
    void stop() override { noteTransportRequest(); m_source.clear(); setState(State::Stopped); }
    void seek(qint64 position) override { noteTransportRequest(); m_position = position; seeks.push_back(position); emit positionChanged(position); }
    void setVolume(double) override {}
    State state() const override { return m_state; }
    bool hasSource() const override { return !m_source.isEmpty(); }
    qint64 position() const override { return m_position; }
    qint64 duration() const override { return 180000; }
    DsdSupport dsdSupport() const override { return {true, true}; }
    void advancePosition(qint64 position) { m_position = position; emit positionChanged(position); }
    QVector<qint64> seeks;
private:
    void setState(State state) { m_state = state; emit stateChanged(state); }
    PlaybackProfile m_profile;
    QUrl m_source;
    State m_state = State::Stopped;
    qint64 m_position = 0;
};

class DelayedExtensionResolver final : public MediaResolver {
public:
    struct Pending {
        Async::RequestId id = 0;
        Track track;
        ResolvePurpose purpose = ResolvePurpose::Play;
        Done done;
    };

    Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override
    {
        const Async::RequestId id = ++m_nextId;
        if (holdResolve) {
            pending.push_back({id, track, purpose, std::move(done)});
            return id;
        }
        deliver(track, purpose, std::move(done));
        return id;
    }

    void cancel(Async::RequestId request) override
    {
        pending.removeIf([request](const Pending &p) { return p.id == request; });
    }

    bool requiresPlaybackAdmission(const Track &track) const override { return track.hasServiceSource(); }

    void admitPlayback(const PlaybackSessionEvent &, AdmissionDone done) override
    {
        QTimer::singleShot(0, [done = std::move(done)]() { done(true, {}); });
    }

    bool sourceIsCurrent(const PlayableSource &source) const override
    {
        return source.lease.leaseId == currentLeaseId;
    }

    void completeNext()
    {
        Q_ASSERT(!pending.isEmpty());
        auto req = std::move(pending.front());
        pending.removeFirst();
        deliver(req.track, req.purpose, std::move(req.done));
    }

    bool holdResolve = false;
    QString currentLeaseId = QStringLiteral("lease-1");
    int generation = 0;
    QVector<Pending> pending;

private:
    void deliver(const Track &track, ResolvePurpose, Done done)
    {
        ++generation;
        currentLeaseId = QStringLiteral("lease-%1").arg(generation);
        PlayableSource src;
        src.local = false;
        src.url = QUrl(QStringLiteral("http://127.0.0.1:9/stream/%1").arg(generation));
        src.extensionId = QStringLiteral("example.svc");
        src.connectionId = QStringLiteral("conn-1");
        src.mediaPath = track.path;
        src.queueOccurrenceId = track.queueOccurrenceId;
        src.lease = MediaLease{src.extensionId, currentLeaseId, track.queueOccurrenceId,
                               src.connectionId, 1, 1, 0, false};
        Async::Result<PlayableSource> result;
        result.status = Async::Status::Ok;
        result.value = std::move(src);
        done(std::move(result));
    }

    Async::RequestId m_nextId = 0;
};

QList<QTimer *> ownershipTimers(OutputController &output, const QList<QTimer *> &before)
{
    QList<QTimer *> result;
    for (auto *timer : output.findChildren<QTimer *>())
        if (!before.contains(timer) && timer->interval() == 1000) result.append(timer);
    return result;
}

QSqlDatabase libraryConnection(const AppCore &core)
{
    for (const auto &name : QSqlDatabase::connectionNames()) {
        if (!name.startsWith(QStringLiteral("main-"))) continue;
        const auto candidate = QSqlDatabase::database(name, false);
        if (candidate.databaseName() == core.databasePath()) return candidate;
    }
    return {};
}

QString persistedProfile(QSqlDatabase db)
{
    QSqlQuery query(db);
    query.prepare(QStringLiteral("SELECT value FROM app_settings WHERE key='playback.profile'"));
    return query.exec() && query.next() ? query.value(0).toString() : QString();
}

bool flushMirror(const std::shared_ptr<SettingsMirror> &mirror, bool expected = true)
{
    struct Result { bool done = false; bool ok = false; };
    auto result = std::make_shared<Result>();
    QObject context;
    mirror->flush(&context, [result](bool ok) { result->done = true; result->ok = ok; });
    return QTest::qWaitFor([result] { return result->done; }, 10000) && result->ok == expected;
}

} // namespace

class OutputNavigationTest final : public QObject {
    Q_OBJECT
private slots:
    // An optional store that fails to open degrades the run instead of
    // preventing startup; the warning travels through the runtime environment.
    bool writeCorruptOptionalStore()
    {
        const QDir root(qEnvironmentVariable("MUZAITEN_STATE_ROOT"));
        if (!QDir().mkpath(root.filePath(QStringLiteral("data")))) return false;
        QFile file(root.filePath(QStringLiteral("data/features.sqlite")));
        const QByteArray junk("not a sqlite database");
        return file.open(QIODevice::WriteOnly) && file.write(junk) == junk.size();
    }

    void init()
    {
        qApp->setProperty("muzaiten.trayEnabled", true);
        qApp->setProperty("muzaiten.trayForced", true);
        QVERIFY(m_stateRoot.isValid());
        if (!qEnvironmentVariableIsEmpty("MUZAITEN_TEST_EVIDENCE_DIR")) {
            m_stateRoot.setAutoRemove(false);
            qInfo("Retained fixture: %s", qPrintable(m_stateRoot.path()));
        }
        QString name = QString::fromLatin1(QTest::currentTestFunction());
        if (qstrlen(QTest::currentDataTag()) > 0) name += QLatin1Char('/') + QString::fromLatin1(QTest::currentDataTag());
        const QString root = m_stateRoot.filePath(name);
        QVERIFY(QDir().mkpath(root));
        qputenv("MUZAITEN_STATE_ROOT", root.toUtf8());
        qputenv("MUZAITEN_DEMO_SILENT_AUDIO", "1");
    }
    void cleanup()
    {
        qApp->setProperty("muzaiten.trayEnabled", false);
        qApp->setProperty("muzaiten.trayForced", false);
        qunsetenv("MUZAITEN_STATE_ROOT");
        qunsetenv("MUZAITEN_DEMO_SILENT_AUDIO");
    }

    // A paused startup request keeps its queue identity and resume position
    // until the first frontend can ask for native device takeover.
    void startupDsdTakeoverWaitsForFirstWindow()
    {
        QVERIFY(writeCorruptOptionalStore());
        FakeAudioGraph graph;
        graph.cards = {{42, 999, QStringLiteral("test-startup-dsd"), QStringLiteral("Test DSD card")}};
        Track dsd;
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
            NavigationFixture saved([] { return new DsdPlayback; });
            QVERIFY(saved.start());
            auto &core = saved.core();
            PlaybackProfile profile;
            profile.allowResample = false;
            profile.deviceId = graph.cards.first().stableId;
            profile.device = QStringLiteral("hw:999");
            core.outputController()->initializeProfile(profile);
            QVERIFY(core.saveActivePlaybackProfile(profile));
            core.player()->resetQueue({dsd, next}, 0);
            core.queueSession()->saveQueueState();
            core.playbackStateKeeper()->shutdown();
            const QJsonObject playback{{QStringLiteral("queueIndex"), 0}, {QStringLiteral("trackPath"), dsd.path},
                                       {QStringLiteral("positionMs"), QStringLiteral("42000")},
                                       {QStringLiteral("state"), QStringLiteral("paused")}};
            QVERIFY(core.settings()->setSetting(QStringLiteral("playback.state"),
                QString::fromUtf8(QJsonDocument(playback).toJson(QJsonDocument::Compact))));
            QVERIFY(flushMirror(core.settings()->mirror()));
            QVERIFY(flushMirror(core.database()->settingsMirror()));
        }
        NavigationFixture restored([] { return new DsdPlayback; });
        QVERIFY(restored.start());
        auto &core = restored.core();
        QTRY_COMPARE(core.player()->queueIndex(), 0);
        QTRY_COMPARE(core.player()->currentTrack().path, dsd.path);
        QTRY_VERIFY(core.player()->pendingDsdTakeoverRequest().has_value());
        const auto pending = core.player()->pendingDsdTakeoverRequest();
        QCOMPARE(pending->track.path, dsd.path);
        QCOMPARE(pending->device, QStringLiteral("hw:999"));
        QCOMPARE(pending->resumePositionMs, qint64{42000});
        QCOMPARE(core.backend()->state(), PlaybackBackend::State::Stopped);
        QVERIFY(restored.window() == nullptr);
        QVERIFY(restored.client()->environment().storageWarnings.join(QStringLiteral("; "))
                    .contains(QStringLiteral("Analysis features unavailable")));
        restored.shell().showWindow();
        QVERIFY(restored.window() != nullptr);
        // The pending DSD prompt owns the status bar; the storage warning
        // waits instead of displacing it.
        QVERIFY(!restored.window()->statusBar()->currentMessage().contains(QStringLiteral("Analysis features unavailable")));
        QVERIFY(restored.drain());
        QTRY_VERIFY(restored.window()->m_dsdTakeoverPromptActive);
        QTRY_VERIFY(restored.client()->snapshot().pendingDsdTakeover.has_value());
        QCOMPARE(restored.client()->snapshot().pendingDsdTakeover->device, QStringLiteral("hw:999"));
        QTRY_VERIFY(restored.window()->statusBar()->currentMessage().contains(QStringLiteral("DSD needs")));
        QCOMPARE(core.player()->queueIndex(), 0);
    }

    void startupDsdTakeoverAcceptanceSettlesResumeAndScrobblers_data()
    {
        QTest::addColumn<bool>("savedPlaying");
        QTest::newRow("playing") << true;
        QTest::newRow("paused") << false;
    }

    // Accepting a startup DSD takeover with a saved position must settle
    // PlaybackStateKeeper once (seeking, resuming scrobblers, signaling
    // settlement, and saving state) without a competing PlayerCore seek timer.
    void startupDsdTakeoverAcceptanceSettlesResumeAndScrobblers()
    {
        QFETCH(bool, savedPlaying);
        FakeAudioGraph graph;
        graph.cards = {{42, 999, QStringLiteral("test-startup-dsd-accept"), QStringLiteral("Test DSD card")}};
        Track dsd;
        dsd.path = m_stateRoot.filePath(QStringLiteral("startup-accept.wav"));
        dsd.filename = QStringLiteral("startup-accept.wav");
        dsd.codec = QStringLiteral("dsf");
        dsd.durationMs = 180000;
        QVERIFY(writeSilentWav(dsd.path));
        Track next;
        next.path = m_stateRoot.filePath(QStringLiteral("next-accept.wav"));
        next.filename = QStringLiteral("next-accept.wav");
        next.codec = QStringLiteral("wav");
        QVERIFY(writeSilentWav(next.path));
        {
            NavigationFixture saved([] { return new DsdPlayback; });
            QVERIFY(saved.start());
            auto &core = saved.core();
            PlaybackProfile profile;
            profile.allowResample = false;
            profile.deviceId = graph.cards.first().stableId;
            profile.device = QStringLiteral("hw:999");
            core.outputController()->initializeProfile(profile);
            QVERIFY(core.saveActivePlaybackProfile(profile));
            core.player()->resetQueue({dsd, next}, 0);
            core.queueSession()->saveQueueState();
            core.playbackStateKeeper()->shutdown();
            const QJsonObject playback{{QStringLiteral("queueIndex"), 0},
                                       {QStringLiteral("trackPath"), dsd.path},
                                       {QStringLiteral("positionMs"), QStringLiteral("42000")},
                                       {QStringLiteral("state"), savedPlaying ? QStringLiteral("playing") : QStringLiteral("paused")}};
            QVERIFY(core.settings()->setSetting(QStringLiteral("playback.state"),
                QString::fromUtf8(QJsonDocument(playback).toJson(QJsonDocument::Compact))));
            QVERIFY(flushMirror(core.settings()->mirror()));
            QVERIFY(flushMirror(core.database()->settingsMirror()));
        }

        DsdPlayback *dsdBackend = nullptr;
        NavigationFixture restored([&dsdBackend] {
            dsdBackend = new DsdPlayback;
            return dsdBackend;
        });
        QVERIFY(restored.start());
        auto &core = restored.core();
        QVERIFY(dsdBackend != nullptr);
        QTRY_VERIFY(core.player()->pendingDsdTakeoverRequest().has_value());
        QCOMPARE(core.player()->pendingDsdTakeoverRequest()->resumePositionMs, qint64{42000});

        // Waiting past the 250 ms settle delay before the window opens must not
        // prematurely settle or overwrite the saved playback state.
        QTest::qWait(350);
        QVERIFY(dsdBackend->seeks.isEmpty());
        const auto savedWhileWaiting = QJsonDocument::fromJson(
            core.settings()->setting(QStringLiteral("playback.state")).toUtf8()).object();
        QCOMPARE(savedWhileWaiting.value(QStringLiteral("positionMs")).toString(), QStringLiteral("42000"));
        QCOMPARE(savedWhileWaiting.value(QStringLiteral("state")).toString(),
                 savedPlaying ? QStringLiteral("playing") : QStringLiteral("paused"));

        QSignalSpy scrobblers(core.playbackStateKeeper(), &PlaybackStateKeeper::resumeScrobblers);
        QSignalSpy positionRestored(core.playbackStateKeeper(), &PlaybackStateKeeper::positionRestored);
        QSignalSpy settled(core.playbackStateKeeper(), &PlaybackStateKeeper::resumeSettled);

        restored.shell().showWindow();
        QVERIFY(restored.window() != nullptr);
        QVERIFY(restored.drain());
        QTRY_VERIFY(restored.window()->m_dsdTakeoverPromptActive);

        // Appending a non-playing track while the startup DSD prompt is open
        // must keep the pending resume intent attached to the same occurrence.
        Track appended = next;
        appended.path = m_stateRoot.filePath(QStringLiteral("startup-dsd-appended.wav"));
        appended.filename = QStringLiteral("startup-dsd-appended.wav");
        appended.title = QStringLiteral("Startup DSD Appended");
        QVERIFY(writeSilentWav(appended.path));
        core.player()->appendTracks({appended});
        QVERIFY(restored.drain());
        QVERIFY(core.player()->pendingDsdTakeoverRequest().has_value());
        QCOMPARE(core.player()->queue().size(), 3);

        restored.window()->resolveDsdTakeoverPrompt(/*accepted=*/true);
        QVERIFY(restored.drain());

        // Appending after DSD playback starts, while still inside the 250 ms
        // settlement window, must also preserve the pending saved-position seek.
        Track appendedDuringSettle = next;
        appendedDuringSettle.path = m_stateRoot.filePath(QStringLiteral("startup-dsd-appended-settling.wav"));
        appendedDuringSettle.filename = QStringLiteral("startup-dsd-appended-settling.wav");
        appendedDuringSettle.title = QStringLiteral("Startup DSD Appended Settling");
        QVERIFY(writeSilentWav(appendedDuringSettle.path));
        QCOMPARE(settled.count(), 0);
        core.player()->appendTracks({appendedDuringSettle});
        QVERIFY(restored.drain());
        QCOMPARE(core.player()->queue().size(), 4);

        QTRY_COMPARE_WITH_TIMEOUT(settled.count(), 1, 5000);
        QCOMPARE(positionRestored.count(), 1);
        QCOMPARE(positionRestored.first().at(0).toLongLong(), qint64{42000});
        QCOMPARE(scrobblers.count(), 1);
        QCOMPARE(scrobblers.first().at(0).value<Track>().path, dsd.path);
        QCOMPARE(scrobblers.first().at(1).toLongLong(), qint64{42000});
        QCOMPARE(scrobblers.first().at(2).toBool(), savedPlaying);
        QCOMPARE(settled.first().at(0).toBool(), true);
        QCOMPARE(settled.first().at(1).toString(), dsd.path);
        QCOMPARE(core.backend()->state(),
                 savedPlaying ? PlaybackBackend::State::Playing : PlaybackBackend::State::Paused);
        QCOMPARE(core.backend()->position(), qint64{42000});
        QCOMPARE(dsdBackend->seeks, QVector<qint64>({42000}));

        // Confirm no late second seek fires after settlement.
        QTest::qWait(350);
        QCOMPARE(dsdBackend->seeks, QVector<qint64>({42000}));
        QCOMPARE(scrobblers.count(), 1);
        const auto savedAfterAccept = QJsonDocument::fromJson(
            core.settings()->setting(QStringLiteral("playback.state")).toUtf8()).object();
        QCOMPARE(savedAfterAccept.value(QStringLiteral("positionMs")).toString(), QStringLiteral("42000"));
        QCOMPARE(savedAfterAccept.value(QStringLiteral("state")).toString(),
                 savedPlaying ? QStringLiteral("playing") : QStringLiteral("paused"));
    }

    // A degraded optional store is reported in the window on open when no DSD
    // prompt is pending.
    void startupStorageWarningsReachTheWindow()
    {
        QVERIFY(writeCorruptOptionalStore());
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        QVERIFY(runtime.client()->environment().storageWarnings.join(QStringLiteral("; "))
                    .contains(QStringLiteral("Analysis features unavailable")));
        runtime.showWindow();
        QVERIFY(runtime.window() != nullptr);
        QVERIFY2(runtime.window()->statusBar()->currentMessage().contains(QStringLiteral("Analysis features unavailable")),
                 qPrintable(runtime.window()->statusBar()->currentMessage()));
    }

    // Closing the window releases it locally, so the window is gone before the
    // runtime has seen the request.
    void closingTheWindowDoesNotWaitForTheRuntime()
    {
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        runtime.showWindow();
        QPointer<MainWindow> first = runtime.window();
        QVERIFY(first != nullptr);
        first->close();
        QVERIFY(runtime.window() == nullptr);
        QVERIFY(runtime.drain());
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(first.isNull());
        runtime.showWindow();
        QVERIFY(runtime.window() != nullptr);
        QVERIFY(runtime.window()->isVisible());
    }

    void closingWithoutTrayQuitsTheRuntime()
    {
        qApp->setProperty("muzaiten.trayEnabled", false);
        qApp->setProperty("muzaiten.trayForced", false);
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        runtime.showWindow();
        QVERIFY(runtime.shell().findChild<QSystemTrayIcon *>() == nullptr);
        QVERIFY(runtime.window() != nullptr);
        runtime.window()->close();
        QTRY_VERIFY(runtime.shell().m_quitting);
        QVERIFY(runtime.shutdown());
    }

    void shareableBannersKeepThePrivateSkipInTheWindow()
    {
        NavigationFixture desktop;
        QVERIFY(desktop.start());
        desktop.showWindow();
        auto *window = desktop.window();
        Track track;
        track.title = QStringLiteral("fixture: private-song");
        const QString reason = QStringLiteral("This item is unavailable (unavailable: player_declined)");
        emit desktop.client()->player()->trackStartSkipped(track, reason, QStringLiteral("unavailable"));
        QCOMPARE(window->statusBar()->currentMessage(), QStringLiteral("Skipped fixture: private-song: ") + reason);
        const auto banners = [window] { return window->uiState().value(QStringLiteral("banners")).toArray(); };
        QCOMPARE(banners().first().toObject(), QJsonObject({{QStringLiteral("code"), QStringLiteral("unavailable")}}));
        window->statusBar()->showMessage(QStringLiteral("Deleted saved queue private-song"));
        QCOMPARE(banners().first().toObject(), QJsonObject({{QStringLiteral("code"), QStringLiteral("notice")}}));
        QVERIFY(!QJsonDocument(window->uiState()).toJson().contains("private-song"));
    }

    void shutdownDeadlineRunsDuringRuntimeThreadExit()
    {
        struct ExitHold {
            QSemaphore entered, release;
        };
        struct OnExit {
            std::shared_ptr<ExitHold> hold;
            ~OnExit() { hold->entered.release(); hold->release.tryAcquire(1, 5000); }
        };
        const auto hold = std::make_shared<ExitHold>();
        DesktopShell shell(RuntimeHost::Mode::Threaded, [hold] {
            thread_local OnExit delayed{hold};
            return new RuntimeTest::InertPlayback;
        });
        QSignalSpy ready(&shell, &DesktopShell::ready);
        QSignalSpy stopped(&shell, &DesktopShell::stopped);
        shell.start(StoreGeneration::select());
        QTRY_COMPARE(ready.size(), 1);
        shell.m_shutdownTimer->setInterval(1000);
        shell.quit();
        QTRY_VERIFY_WITH_TIMEOUT(hold->entered.available(), 3000);
        QTRY_COMPARE_WITH_TIMEOUT(stopped.size(), 1, 2500);
        QVERIFY(!stopped.first().first().toBool());
        QVERIFY(!shell.m_runtime->isDrained());
        hold->release.release();
        QTRY_VERIFY(shell.m_runtime->isDrained());
    }

    // A release that started before the user reopened the window cannot delete
    // the window the runtime answered after the reopen.
    void releaseEchoCannotDeleteAReopenedWindow()
    {
        DesktopShell shell(RuntimeHost::Mode::Threaded, [] { return new RuntimeTest::InertPlayback; });
        bool ready = false;
        bool stopped = false;
        bool clean = false;
        QObject::connect(&shell, &DesktopShell::ready, &shell, [&ready] { ready = true; });
        QObject::connect(&shell, &DesktopShell::stopped, &shell, [&stopped, &clean](bool value) {
            stopped = true;
            clean = value;
        });
        const auto shutdown = qScopeGuard([&shell] { shell.quit(); });
        shell.start(StoreGeneration::select());
        QVERIFY(QTest::qWaitFor([&ready] { return ready; }, 10000));
        shell.showWindow();
        QVERIFY(shell.window() != nullptr);

        // Hold the runtime with a request it cannot pass, so the release below
        // is answered only after the reopened window exists.
        QSemaphore started;
        QSemaphore proceed;
        shell.client()->post([&started, &proceed](AppCore &) {
            started.release();
            proceed.acquire();
        });
        QVERIFY(started.tryAcquire(1, 10000));
        shell.releaseWindow();
        shell.showWindow();
        MainWindow *reopened = shell.window();
        QVERIFY(reopened != nullptr);
        proceed.release();

        bool settled = false;
        shell.client()->barrier(&shell, [&settled] { settled = true; });
        QVERIFY(QTest::qWaitFor([&settled] { return settled; }, 10000));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        if (shell.window() != reopened) QFAIL("the release answered after the reopen deleted its window");
        QVERIFY(reopened->isVisible());

        // A release the runtime originates now does close that window.
        shell.client()->releaseWindow();
        QTRY_VERIFY(shell.window() == nullptr);

        shell.quit();
        QVERIFY(QTest::qWaitFor([&stopped] { return stopped; }, 10000));
        QVERIFY(clean);
    }

    // The deep-tier idle release addresses the cache facade the window holds.
    void artworkCacheFacadeAcceptsTheDeepRelease()
    {
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        auto *cache = runtime.shell().m_artwork;
        QVERIFY(cache != nullptr);
        QVERIFY(cache->metaObject()->indexOfMethod("releaseCacheMemory()") >= 0);
        QVERIFY(QMetaObject::invokeMethod(cache, "releaseCacheMemory", Qt::QueuedConnection));
    }

    // The tray carries Previous, middle-click play/pause and the now-playing
    // tooltip.
    void trayOffersPreviousMiddleClickAndNowPlayingTooltip()
    {
        NavigationFixture runtime([] { return new RuntimeTest::InertPlayback; });
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        auto *tray = runtime.shell().findChild<QSystemTrayIcon *>();
        QVERIFY(tray != nullptr && tray->contextMenu() != nullptr);
        const auto action = [tray](const QString &text) -> QAction * {
            for (QAction *candidate : tray->contextMenu()->actions())
                if (candidate->text() == text) return candidate;
            return nullptr;
        };
        QAction *previous = action(QStringLiteral("Previous"));
        QVERIFY(previous != nullptr);
        QCOMPARE(tray->toolTip(), QStringLiteral("muzaiten"));

        Track first;
        first.path = m_stateRoot.filePath(QStringLiteral("tray-first.wav"));
        first.filename = QStringLiteral("tray-first.wav");
        first.artistName = QStringLiteral("Artist");
        first.title = QStringLiteral("First");
        QVERIFY(writeSilentWav(first.path));
        Track second = first;
        second.path = m_stateRoot.filePath(QStringLiteral("tray-second.wav"));
        second.filename = QStringLiteral("tray-second.wav");
        second.title = QStringLiteral("Second");
        QVERIFY(writeSilentWav(second.path));
        runtime.client()->player()->resetQueue({first, second}, 1);
        runtime.client()->player()->presentTrack(second);
        QVERIFY(runtime.drain());
        QTRY_COMPARE(tray->toolTip(), QStringLiteral("Artist - Second"));

        previous->trigger();
        QVERIFY(runtime.drain());
        QCOMPARE(core.player()->queueIndex(), 0);
        QTRY_COMPARE(tray->toolTip(), QStringLiteral("Artist - First"));
        QCOMPARE(core.backend()->state(), PlaybackBackend::State::Playing);

        emit tray->activated(QSystemTrayIcon::MiddleClick);
        QVERIFY(runtime.drain());
        QCOMPARE(core.backend()->state(), PlaybackBackend::State::Paused);
        core.backend()->stop();

        runtime.client()->player()->presentTrack(Track{});
        QVERIFY(runtime.drain());
        QTRY_COMPARE(tray->toolTip(), QStringLiteral("muzaiten"));
    }

    void dsdPlannerSurvivesWindowRelease()
    {
        FakeAudioGraph graph;
        graph.cards = {{43, 999, QStringLiteral("test-headless-dsd"), QStringLiteral("Test headless DSD card")}};
        NavigationFixture runtime([] { return new DsdPlayback; });
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        runtime.showWindow();
        QPointer<MainWindow> released = runtime.window();
        runtime.releaseWindow();
        QVERIFY(released.isNull());
        PlaybackProfile active = core.activePlaybackProfile();
        active.allowResample = false;
        active.deviceId = graph.cards.first().stableId;
        active.device = QStringLiteral("hw:999");
        core.outputController()->initializeProfile(active);
        QVERIFY(runtime.drain());
        runtime.showWindow();
        QCOMPARE(runtime.window()->m_playbackProfile.allowResample, false);
        runtime.releaseWindow();
        QVERIFY(runtime.window() == nullptr);
        Track track;
        track.path = m_stateRoot.filePath(QStringLiteral("headless.dsf"));
        track.filename = QStringLiteral("headless.dsf");
        track.codec = QStringLiteral("dsf");
        QFile file(track.path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("synthetic"), qint64{9});
        file.close();
        QString reason;
        connect(core.player(), &PlayerCore::trackStartSkipped, &core,
                [&reason](const Track &, const QString &value) { reason = value; });
        core.player()->appendTracks({track});
        core.player()->playAt(0);
        QTRY_VERIFY(reason.contains(QStringLiteral("Open the window")));
    }

    // A failed durable write reports an error without undoing the selected
    // output; a later successful write saves the current logical selection.
    void outputChoiceRemainsActiveWhenStorageRejectsIt()
    {
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        const auto mirror = core.database()->settingsMirror();
        QVERIFY(flushMirror(mirror));
        auto library = libraryConnection(core);
        QVERIFY(library.isValid());
        const QString saved = persistedProfile(library);
        QSqlQuery query(library);
        QVERIFY(query.exec(QStringLiteral("CREATE TRIGGER reject_profile_insert BEFORE INSERT ON app_settings "
            "WHEN NEW.key='playback.profile' BEGIN SELECT RAISE(ABORT,'synthetic profile write failure'); END")));
        QVERIFY(query.exec(QStringLiteral("CREATE TRIGGER reject_profile_update BEFORE UPDATE ON app_settings "
            "WHEN NEW.key='playback.profile' BEGIN SELECT RAISE(ABORT,'synthetic profile write failure'); END")));
        const auto restoreWrites = qScopeGuard([&query] {
            query.exec(QStringLiteral("DROP TRIGGER IF EXISTS reject_profile_insert"));
            query.exec(QStringLiteral("DROP TRIGGER IF EXISTS reject_profile_update"));
        });
        QSignalSpy failures(mirror.get(), &SettingsMirror::writeFailed);
        auto windowOwner = runtime.makeWindow();
        auto &window = *windowOwner;
        PlaybackProfile active = core.activePlaybackProfile();
        active.sharedEndpoint = QStringLiteral("synthetic-output");
        active.allowResample = false;
        window.applyProfileTransition(window.m_playbackProfile, active);
        QVERIFY(runtime.drain());
        QCOMPARE(core.activePlaybackProfile().sharedEndpoint, QStringLiteral("synthetic-output"));
        QCOMPARE(playbackProfileFromJson(mirror->setting(QStringLiteral("playback.profile"))).sharedEndpoint,
                 QStringLiteral("synthetic-output"));
        QVERIFY(flushMirror(mirror, false));
        QTRY_VERIFY(!failures.isEmpty());
        QCOMPARE(persistedProfile(library), saved);
        QTRY_VERIFY(window.statusBar()->currentMessage().contains(QStringLiteral("settings write failed"), Qt::CaseInsensitive));
        QVERIFY(query.exec(QStringLiteral("DROP TRIGGER reject_profile_insert")));
        QVERIFY(query.exec(QStringLiteral("DROP TRIGGER reject_profile_update")));
        emit core.backend()->sharedEndpointChosenExternally(QStringLiteral("mixer-output"), QStringLiteral("Mixer"));
        QVERIFY(flushMirror(mirror));
        QVERIFY(runtime.drain());
        const auto stored = playbackProfileFromJson(persistedProfile(library));
        QCOMPARE(stored.sharedEndpoint, QStringLiteral("mixer-output"));
        QCOMPARE(stored.allowResample, false);
        QVERIFY(core.playbackProfileSaveError().isEmpty());
        QTRY_COMPARE(window.m_playbackProfile.sharedEndpoint, QStringLiteral("mixer-output"));
        QCOMPARE(window.m_playbackProfile.allowResample, false);
    }

    void overlappingProfileTransitionsIgnoreStopAfterTrigger()
    {
        FakeAudioGraph graph;
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        auto *output = core.outputController();
        Track track;
        track.path = m_stateRoot.filePath(QStringLiteral("profile-transition.wav"));
        QVERIFY(writeSilentWav(track.path));
        core.player()->resetQueue({track}, 0);
        const auto before = output->findChildren<QTimer *>();
        PlaybackProfile next;
        next.device = QStringLiteral("hw:stop-after-profile-test");
        output->applyOutputProfile(next, next.device, -1, 0, 0, true, true, {});
        output->applyOutputProfile(next, next.device, -1, 0, 0, true, true, {});
        const auto waits = ownershipTimers(*output, before);
        QCOMPARE(waits.size(), 2);
        emit core.player()->stopAfterTriggered();
        for (auto *timer : waits)
            for (int tick = 0; tick < 11; ++tick)
                QVERIFY(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
        QVERIFY(!core.backend()->hasSource());
    }

    void sharedEndpointPersistsAndIsSurfaced()
    {
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        auto windowOwner = runtime.makeWindow();
        auto &window = *windowOwner;
        PlaybackProfile profile;
        profile.sharedEndpoint = QStringLiteral("desk_dac");
        profile.sharedEndpointLabel = QStringLiteral("Desk DAC");
        profile.sharedEndpointFallback = true;
        window.applyProfileTransition(window.m_playbackProfile, profile);
        QVERIFY(runtime.drain());
        QCOMPARE(window.m_playbackProfile.sharedEndpoint, QStringLiteral("desk_dac"));
        QCOMPARE(window.m_playbackProfile.sharedEndpointLabel, QStringLiteral("Desk DAC"));
        QVERIFY(window.m_playbackProfile.sharedEndpointFallback);
        QVERIFY(!window.m_outputIndicator->isHidden());
        QCOMPARE(window.m_outputIndicator->text(), QStringLiteral("Output choice unsupported"));
        const auto status = ipcRequest(core, QStringLiteral("status")).value(QStringLiteral("output")).toObject();
        QCOMPARE(status.value(QStringLiteral("route")).toString(), QStringLiteral("unsupported"));
        QCOMPARE(status.value(QStringLiteral("preferred")).toString(), QStringLiteral("desk_dac"));
        emit core.backend()->sharedEndpointChosenExternally(QStringLiteral("virtual_mix"), QStringLiteral("Virtual mix"));
        QVERIFY(runtime.drain());
        QCOMPARE(window.m_playbackProfile.sharedEndpoint, QStringLiteral("virtual_mix"));
        const auto saved = QJsonDocument::fromJson(core.database()->setting(QStringLiteral("playback.profile")).toUtf8()).object();
        QCOMPARE(saved.value(QStringLiteral("sharedEndpoint")).toString(), QStringLiteral("virtual_mix"));
        QCOMPARE(saved.value(QStringLiteral("sharedEndpointLabel")).toString(), QStringLiteral("Virtual mix"));
        window.applyProfileTransition(window.m_playbackProfile, PlaybackProfile{});
        QVERIFY(runtime.drain());
        QVERIFY(window.m_outputIndicator->isHidden());
    }

    void directIdentityRefusesReusedNumber()
    {
        FakeAudioGraph graph;
        graph.cards = {{41, 2, QStringLiteral("alsa_card.b"), QStringLiteral("Card B")}};
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        auto windowOwner = runtime.makeWindow();
        auto &window = *windowOwner;
        const auto profile = directProfile(QStringLiteral("alsa_card.a"), QStringLiteral("hw:2"));
        window.applyProfileTransition(window.m_playbackProfile, profile);
        QVERIFY(runtime.drain());
        QCOMPARE(window.m_playbackProfile.device, QStringLiteral("hw:2"));
        emit core.backend()->errorOccurred(QStringLiteral("Device or resource busy"));
        QVERIFY(runtime.drain());
        QVERIFY(window.m_takeOverDeviceButton->isHidden());
        window.attemptDeviceTakeover();
        QVERIFY(runtime.drain());
        Track track;
        track.path = m_stateRoot.filePath(QStringLiteral("direct.wav"));
        QVERIFY(writeSilentWav(track.path));
        core.player()->resetQueue({track}, 0);
        core.player()->playAt(0);
        QTRY_COMPARE(core.backend()->state(), PlaybackBackend::State::Buffering);
        QCOMPARE(core.backend()->outputStatus().preferredLabel, QStringLiteral("Card A"));
        QTRY_COMPARE(window.m_outputIndicator->text(), QStringLiteral("Waiting for Card A"));
        QVERIFY(!window.m_outputIndicator->isHidden());
        window.applyProfileTransition(window.m_playbackProfile, profile.toSharedMode());
        QVERIFY(runtime.drain());
        QVERIFY2(graph.profileSwitches.isEmpty(), "card B was switched");
        core.backend()->stop();
    }

    void deviceOwnershipWaitDoesNotBlockTheWindow()
    {
        FakeAudioGraph graph;
        graph.cards = {{42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A"), true, false}};
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        auto *output = runtime.core().outputController();
        graph.readDelayMs = 300;
        int finished = 0;
        QElapsedTimer clock;
        clock.start();
        output->waitForDeviceOwnership(QStringLiteral("hw:3"), QStringLiteral("alsa_card.a"), true, -1, [&] { ++finished; });
        QVERIFY(clock.elapsed() < 200);
        QCOMPARE(finished, 0);
        QTRY_VERIFY(graph.dumps >= 1);
        QCOMPARE(finished, 0);
        graph.cards[0].hasSink = true;
        QTRY_COMPARE_WITH_TIMEOUT(finished, 1, 5000);
        graph.cards[0].hasSink = false;
        output->waitForDeviceOwnership(QStringLiteral("hw:3"), QStringLiteral("alsa_card.a"), true, -1, [&] { ++finished; });
        ++output->m_transition;
        graph.cards[0].hasSink = true;
        const int reads = graph.dumps;
        QTest::qWait(1800);
        QCOMPARE(finished, 1);
        QVERIFY(graph.dumps <= reads + 1);
    }

    void dsdPromptLooksUpItsDeviceOnce()
    {
        FakeAudioGraph graph;
        graph.cards = {{42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A")}};
        NavigationFixture runtime([] { return new DsdPlayback; });
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        auto windowOwner = runtime.makeWindow();
        auto &window = *windowOwner;
        auto *output = core.outputController();
        qint64 fakeNowMs = 5000;
        output->setClock([&fakeNowMs] { return fakeNowMs; });
        output->initializeProfile(directProfile(QStringLiteral("alsa_card.a"), QStringLiteral("hw:3")));
        output->showDsdTakeoverPrompt(Track{}, QStringLiteral("hw:3"));
        QVERIFY(runtime.drain());
        const int reads = graph.dumps;
        QSignalSpy promptUpdates(output, &OutputController::takeoverPromptChanged);
        for (int tick = 0; tick < 3; ++tick) {
            fakeNowMs += 1000;
            QVERIFY(!output->pollPromptDeadline());
        }
        QVERIFY(runtime.drain());
        QCOMPARE(graph.dumps, reads);
        QCOMPARE(promptUpdates.size(), 0);
        QCOMPARE(output->takeoverSecondsRemaining(), 7);
        QCOMPARE(output->takeoverDeadlineMonotonicMs(), qint64{15000});
        QVERIFY(window.statusBar()->currentMessage().startsWith(QStringLiteral("DSD needs Card A.")));
        window.resolveDsdTakeoverPrompt(false);
        QVERIFY(runtime.drain());
        QCOMPARE(output->takeoverRequestId(), quint64{0});
    }

    // Quitting keeps a bit-perfect card off PipeWire; only a card taken over
    // for DSD returns to the sound server.
    void quitKeepsABitPerfectCardOffPipeWire()
    {
        FakeAudioGraph graph;
        graph.cards = {{42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A"), false, false}};
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        runtime.core().outputController()->initializeProfile(
            directProfile(QStringLiteral("alsa_card.a"), QStringLiteral("hw:3")));
        QVERIFY(runtime.shutdown());
        QVERIFY2(graph.profileSwitches.isEmpty(), "quit returned the bit-perfect card to PipeWire");
    }

    // A delayed DSD start that a transport command superseded must decline its
    // pending takeover instead of leaving the player waiting with the card held.
    void supersededDsdStartDeclinesTheTakeover()
    {
        FakeAudioGraph graph;
        graph.cards = {{42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A")}};
        NavigationFixture runtime([] { return new DsdPlayback; });
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        auto windowOwner = runtime.makeWindow();
        auto *output = core.outputController();
        PlaybackProfile profile;
        profile.mode = QStringLiteral("shared");
        profile.deviceId = QStringLiteral("alsa_card.a");
        profile.device = QStringLiteral("hw:3");
        profile.allowResample = false;
        output->initializeProfile(profile);
        Track dsd;
        dsd.path = m_stateRoot.filePath(QStringLiteral("takeover.dsf"));
        dsd.durationMs = 20000;
        dsd.codec = QStringLiteral("dsf");
        QVERIFY(writeSilentWav(dsd.path));
        core.player()->resetQueue({dsd}, 0);
        core.player()->playAt(0);
        QTRY_VERIFY_WITH_TIMEOUT(core.player()->pendingDsdTakeoverRequest().has_value(), 5000);
        const quint64 id = output->takeoverRequestId();
        QVERIFY(id != 0);

        output->resolveDsdTakeover(id, true);
        runtime.client()->backend()->seek(1000);
        QVERIFY(runtime.drain());
        QTest::qWait(600);

        QVERIFY(!core.player()->pendingDsdTakeoverRequest().has_value());
        QCOMPARE(core.backend()->state(), PlaybackBackend::State::Stopped);
    }

    void directIdentityRecoversAtNewNumber()
    {
        FakeAudioGraph graph;
        graph.cards = {{41, 2, QStringLiteral("alsa_card.b"), QStringLiteral("Card B")}};
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        core.outputController()->initializeProfile(directProfile(QStringLiteral("alsa_card.a"), QStringLiteral("hw:2")));
        Track track;
        track.path = m_stateRoot.filePath(QStringLiteral("direct.wav"));
        QVERIFY(writeSilentWav(track.path));
        core.player()->resetQueue({track}, 0);
        core.player()->playAt(0);
        QCOMPARE(core.backend()->state(), PlaybackBackend::State::Buffering);
        graph.cards.append({42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A"), false, false});
        core.directDevices()->invalidate();
        emit core.directDevices()->cardsChanged();
        QTRY_COMPARE_WITH_TIMEOUT(core.backend()->state(), PlaybackBackend::State::Playing, 5000);
        QCOMPARE(core.backend()->outputStatus().route, OutputStatus::Route::Direct);
        QCOMPARE(core.directDevices()->resolve(QStringLiteral("alsa_card.a"), QStringLiteral("hw:2")).hwPath, QStringLiteral("hw:3"));
        QVERIFY(graph.profileSwitches.isEmpty());
        core.backend()->stop();
    }

    void identityChangeDuringOwnershipWaitIsCaught()
    {
        FakeAudioGraph graph;
        graph.cards = {{42, 2, QStringLiteral("alsa_card.a"), QStringLiteral("Card A")}};
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        auto *output = core.outputController();
        output->initializeProfile(directProfile(QStringLiteral("alsa_card.a"), QStringLiteral("hw:2")));
        Track track;
        track.path = m_stateRoot.filePath(QStringLiteral("direct.wav"));
        QVERIFY(writeSilentWav(track.path));
        core.player()->resetQueue({track}, 0);
        const auto before = output->findChildren<QTimer *>();
        output->attemptDeviceTakeover();
        const QVector<QPair<int, int>> takenOver{{42, 0}};
        QCOMPARE(graph.profileSwitches, takenOver);
        const auto waits = ownershipTimers(*output, before);
        QCOMPARE(waits.size(), 1);
        graph.cards = {{41, 2, QStringLiteral("alsa_card.b"), QStringLiteral("Card B"), false, false}};
        core.directDevices()->invalidate();
        QVERIFY(QMetaObject::invokeMethod(waits.first(), "timeout", Qt::DirectConnection));
        QTRY_COMPARE_WITH_TIMEOUT(core.backend()->state(), PlaybackBackend::State::Buffering, 3000);
        QCOMPARE(graph.profileSwitches, takenOver);
        core.backend()->stop();
    }

    void supersededOutputChangeStandsDown()
    {
        FakeAudioGraph graph;
        graph.cards = {{42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A"), false, true}};
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        auto *output = core.outputController();
        const auto before = output->findChildren<QTimer *>();
        output->applyOutputProfile(directProfile(QStringLiteral("alsa_card.a"), QStringLiteral("hw:3")), {}, -1, -1, 0, false, false, {});
        const auto waits = ownershipTimers(*output, before);
        QCOMPARE(waits.size(), 1);
        output->applyOutputProfile(PlaybackProfile{}, {}, -1, -1, 0, false, false, {});
        QCOMPARE(core.backend()->outputStatus().route, OutputStatus::Route::System);
        for (int tick = 0; tick < 11; ++tick)
            QVERIFY(QMetaObject::invokeMethod(waits.first(), "timeout", Qt::DirectConnection));
        QCOMPARE(core.backend()->outputStatus().route, OutputStatus::Route::System);
    }

    // Raising an existing window keeps the state the user left it in: a
    // maximized window stays maximized, including across release and reopen,
    // and a minimized one comes back visible.
    void showWindowPreservesMaximizedState()
    {
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        runtime.showWindow();
        MainWindow *window = runtime.window();
        QVERIFY(window != nullptr);

        window->showMaximized();
        QVERIFY(window->isMaximized());
        runtime.showWindow();
        QCOMPARE(runtime.window(), window);
        QVERIFY(window->isMaximized());

        window->showMinimized();
        QVERIFY(window->isMinimized());
        runtime.showWindow();
        QVERIFY(!window->isMinimized());
        QVERIFY(window->isVisible());

        window->showMaximized();
        QVERIFY(window->isMaximized());
        runtime.releaseWindow();
        QVERIFY(runtime.window() == nullptr);
        runtime.showWindow();
        QVERIFY(runtime.window() != nullptr);
        QVERIFY(runtime.window()->isMaximized());
    }

    void directCheckOutlivesTheWindow()
    {
        FakeAudioGraph graph;
        graph.cards = {{42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A"), false, false}};
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        runtime.showWindow();
        runtime.releaseWindow();
        core.outputController()->initializeProfile(directProfile(QStringLiteral("alsa_card.a"), QStringLiteral("hw:2")));
        Track track;
        track.path = m_stateRoot.filePath(QStringLiteral("headless.wav"));
        QVERIFY(writeSilentWav(track.path));
        core.player()->resetQueue({track}, 0);
        core.player()->playAt(0);
        QTRY_COMPARE_WITH_TIMEOUT(core.backend()->state(), PlaybackBackend::State::Playing, 5000);
        graph.cards.clear();
        core.directDevices()->invalidate();
        core.player()->playAt(0);
        QCOMPARE(core.backend()->state(), PlaybackBackend::State::Buffering);
        core.backend()->stop();
    }

    void savedOutputAppliesBeforeTheWindow()
    {
        FakeAudioGraph graph;
        graph.cards = {{42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A"), false, false}};
        {
            NavigationFixture runtime;
            QVERIFY(runtime.start());
            QVERIFY(runtime.core().saveActivePlaybackProfile(directProfile(QStringLiteral("alsa_card.a"), QStringLiteral("hw:2"))));
            QVERIFY(flushMirror(runtime.core().database()->settingsMirror()));
        }
        {
            NavigationFixture runtime;
            QVERIFY(runtime.start());
            auto &core = runtime.core();
            QCOMPARE(core.backend()->outputStatus().route, OutputStatus::Route::Direct);
            {
                auto window = runtime.makeWindow();
                QCOMPARE(window->m_playbackProfile.device, QStringLiteral("hw:3"));
            }
            PlaybackProfile shared;
            shared.sharedEndpoint = QStringLiteral("desk_dac");
            QVERIFY(core.database()->setSetting(QStringLiteral("playback.profile"), playbackProfileToJson(shared)));
            QVERIFY(flushMirror(core.database()->settingsMirror()));
        }
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        QCOMPARE(runtime.core().backend()->outputStatus().preferredEndpoint, QStringLiteral("desk_dac"));
        QVERIFY(runtime.core().saveActivePlaybackProfile(PlaybackProfile{}));
    }

    void savedVolumeAppliesBeforeTheFirstSnapshot()
    {
        {
            SettingsStore state(QDir(AppPaths::stateDir()).filePath(QStringLiteral("state.sqlite")));
            QVERIFY(state.isOpen());
            QVERIFY(state.setSetting(QStringLiteral("volume"), QStringLiteral("25")));
            QVERIFY(RuntimeFixture::flushSettings(state));
        }
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        QCOMPARE(runtime.client()->snapshot().volume, 0.25);
        auto window = runtime.makeWindow();
        QCOMPARE(window->m_playerBar->volume(), 25);
    }

    void queueMutationDoesNotRedeliverTheCurrentTrack()
    {
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        Track current;
        current.path = QStringLiteral("/music/current.flac");
        Track appended;
        appended.path = QStringLiteral("/music/appended.flac");
        core.player()->resetQueue({current}, 0);
        core.player()->presentTrack(current);
        QVERIFY(runtime.drain());
        QTRY_COMPARE(runtime.client()->player()->currentTrack().path, current.path);

        const auto queuedRevision = runtime.client()->snapshot().queue.contentRevision;
        QSignalSpy updates(runtime.client()->player(), &PlayerClient::currentTrackUpdated);
        core.player()->appendTracks({appended});
        QVERIFY(runtime.drain());
        QTRY_VERIFY(runtime.client()->snapshot().queue.contentRevision > queuedRevision);
        QCOMPARE(updates.count(), 0);

        const auto refreshedRevision = runtime.client()->snapshot().queue.contentRevision;
        Track refreshed = current;
        refreshed.title = QStringLiteral("Refreshed title");
        core.player()->patchTracksFromMetadata({refreshed});
        QVERIFY(runtime.drain());
        QTRY_VERIFY(runtime.client()->snapshot().queue.contentRevision > refreshedRevision);
        QTRY_COMPARE(updates.count(), 1);
    }

    void inPlaceUpdateRefreshesTheCoverWithoutClearingIt()
    {
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        Track current;
        current.path = QStringLiteral("/music/current.flac");
        core.player()->resetQueue({current}, 0);
        core.player()->presentTrack(current);
        QVERIFY(runtime.drain());
        auto windowOwner = runtime.makeWindow();
        auto &window = *windowOwner;
        QTRY_COMPARE(window.m_player->currentTrack().path, current.path);
        QImage cover(8, 8, QImage::Format_RGB32);
        cover.fill(Qt::red);
        window.m_playerBar->setAlbumArt(cover);
        const auto generation = window.m_currentArtGeneration;

        // Connected after the window's own handler, so it observes the cover
        // the update left on screen before any artwork reply arrives.
        bool fallbackAfterUpdate = true;
        connect(window.m_player, &PlayerClient::currentTrackUpdated, &window, [&] {
            fallbackAfterUpdate = window.m_playerBar->m_usingArtFallback;
        });
        Track refreshed = current;
        refreshed.title = QStringLiteral("Refreshed title");
        core.player()->patchTracksFromMetadata({refreshed});
        QVERIFY(runtime.drain());
        QTRY_VERIFY2(window.m_currentArtGeneration > generation, "an in-place update requests the cover again");
        QVERIFY2(!fallbackAfterUpdate, "the cover on screen stays until the reply replaces it");
    }

    void queuedWorkSurvivesTheShutdownRequest()
    {
        RuntimeFixture runtime;
        QVERIFY(runtime.start());
        auto applied = std::make_shared<bool>(false);
        runtime.client().post([applied](AppCore &) { *applied = true; });
        QVERIFY(runtime.shutdown());
        QVERIFY(*applied);
    }

    void queryWorkRunsWhenItsContextIsGone()
    {
        RuntimeFixture runtime;
        QVERIFY(runtime.start());
        auto *context = new QObject;
        auto ran = std::make_shared<bool>(false);
        auto completed = std::make_shared<bool>(false);
        runtime.client().query(context,
            [ran](AppCore &) { *ran = true; return QJsonObject{}; },
            [completed](Async::Result<QJsonObject>) { *completed = true; });
        delete context;
        QVERIFY(runtime.drain());
        QVERIFY(*ran);
        QVERIFY(!*completed);
    }

    void waitingStartKeepsTheQueue()
    {
        FakeAudioGraph graph;
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        core.outputController()->initializeProfile(directProfile(QStringLiteral("alsa_card.a"), QStringLiteral("hw:2")));
        QJsonArray paths;
        for (const char *name : {"one.wav", "two.wav", "three.wav"}) {
            const auto path = m_stateRoot.filePath(QString::fromLatin1(name));
            QVERIFY(writeSilentWav(path));
            paths.append(path);
        }
        const auto reply = ipcRequest(core, QStringLiteral("enqueue"),
            {{QStringLiteral("paths"), paths}, {QStringLiteral("play"), true}});
        QVERIFY(reply.value(QStringLiteral("ok")).toBool());
        QCOMPARE(core.backend()->state(), PlaybackBackend::State::Buffering);
        QCOMPARE(core.player()->queue().size(), 3);
        QTest::qWait(300);
        QCOMPARE(core.player()->queue().size(), 3);
        QCOMPARE(core.player()->queueIndex(), 0);
        core.backend()->stop();
    }

    void mixerChoiceIsSavedWithoutAWindow()
    {
        const auto savedEndpoint = [](AppCore &core) {
            return playbackProfileFromJson(core.database()->setting(QStringLiteral("playback.profile"))).sharedEndpoint;
        };
        {
            NavigationFixture runtime;
            QVERIFY(runtime.start());
            auto &core = runtime.core();
            PlaybackProfile profile;
            profile.sharedEndpoint = QStringLiteral("desk_dac");
            profile.releaseSinkOnPause = false;
            core.outputController()->initializeProfile(profile);
            QVERIFY(core.saveActivePlaybackProfile(profile));
            emit core.backend()->sharedEndpointChosenExternally(QStringLiteral("virtual_mix"), QStringLiteral("Virtual mix"));
            QCOMPARE(savedEndpoint(core), QStringLiteral("virtual_mix"));
            QVERIFY(!playbackProfileFromJson(core.database()->setting(QStringLiteral("playback.profile"))).releaseSinkOnPause);
            {
                auto window = runtime.makeWindow();
                QCOMPARE(window->m_playbackProfile.sharedEndpoint, QStringLiteral("virtual_mix"));
            }
            QVERIFY(runtime.drain());
            emit core.backend()->sharedEndpointChosenExternally(QStringLiteral("headphones"), QStringLiteral("Headphones"));
            QCOMPARE(savedEndpoint(core), QStringLiteral("headphones"));
            auto recreated = runtime.makeWindow();
            QCOMPARE(recreated->m_playbackProfile.sharedEndpoint, QStringLiteral("headphones"));
            QCOMPARE(recreated->m_playbackProfile.sharedEndpointLabel, QStringLiteral("Headphones"));
            emit core.backend()->sharedEndpointChosenExternally(QStringLiteral("desk_dac"), QStringLiteral("Desk DAC"));
            QVERIFY(runtime.drain());
            QCOMPARE(recreated->m_playbackProfile.sharedEndpoint, QStringLiteral("desk_dac"));
            QCOMPARE(savedEndpoint(core), QStringLiteral("desk_dac"));
            QVERIFY(flushMirror(core.database()->settingsMirror()));
        }
        NavigationFixture restarted;
        QVERIFY(restarted.start());
        QCOMPARE(restarted.core().backend()->outputStatus().preferredEndpoint, QStringLiteral("desk_dac"));
        QVERIFY(restarted.core().saveActivePlaybackProfile(PlaybackProfile{}));
    }

    void outputChangeWhileWaitingResumesHeldTrack_data()
    {
        QTest::addColumn<bool>("pausedWait");
        QTest::newRow("waiting to play") << false;
        QTest::newRow("paused while waiting") << true;
    }
    void outputChangeWhileWaitingResumesHeldTrack()
    {
        QFETCH(bool, pausedWait);
        FakeAudioGraph graph;
        graph.cards = {{42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A"), false, false}};
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        auto windowOwner = runtime.makeWindow();
        auto &window = *windowOwner;
        core.outputController()->initializeProfile(directProfile(QStringLiteral("alsa_card.a"), QStringLiteral("hw:3")));
        Track track;
        track.path = m_stateRoot.filePath(QStringLiteral("held.wav"));
        track.durationMs = 20000;
        QVERIFY(writeSilentWav(track.path, 20));
        core.player()->resetQueue({track}, 0);
        core.player()->playAt(0);
        QTRY_COMPARE_WITH_TIMEOUT(core.backend()->state(), PlaybackBackend::State::Playing, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(core.backend()->position() >= 1500, 8000);
        core.backend()->pause();
        graph.cards.clear();
        core.directDevices()->invalidate();
        core.backend()->resume();
        QCOMPARE(core.backend()->state(), PlaybackBackend::State::Buffering);
        const auto held = core.backend()->position();
        QVERIFY(held >= 1500);
        if (pausedWait) {
            core.backend()->pause();
            QCOMPARE(core.backend()->state(), PlaybackBackend::State::Paused);
        }
        window.applyProfileTransition(window.m_playbackProfile, PlaybackProfile{});
        QVERIFY(runtime.drain());
        const auto expected = pausedWait ? PlaybackBackend::State::Paused : PlaybackBackend::State::Playing;
        QTRY_COMPARE_WITH_TIMEOUT(core.backend()->state(), expected, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(core.backend()->position() >= held - 300, 5000);
        QCOMPARE(core.player()->currentTrack().path, track.path);
        QCOMPARE(core.backend()->outputStatus().route, OutputStatus::Route::System);
        core.backend()->stop();
    }

    // A queue edit that leaves the current track alone does not cancel the
    // resume belonging to an output switch.
    void queueEditDuringOutputWaitKeepsResume_data()
    {
        QTest::addColumn<QString>("edit");
        QTest::newRow("runtime append") << QStringLiteral("append");
        QTest::newRow("ipc enqueue") << QStringLiteral("enqueue");
    }
    void queueEditDuringOutputWaitKeepsResume()
    {
        QFETCH(QString, edit);
        FakeAudioGraph graph;
        graph.cards = {{42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A"), false, false}};
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        auto *output = core.outputController();
        Track track;
        track.path = m_stateRoot.filePath(QStringLiteral("queued-resume.wav"));
        track.durationMs = 120000;
        QVERIFY(writeSilentWav(track.path, 20));
        core.player()->resetQueue({track}, 0);
        core.player()->playAt(0);
        QTRY_COMPARE_WITH_TIMEOUT(core.backend()->state(), PlaybackBackend::State::Playing, 5000);
        core.backend()->stop();

        const auto before = output->findChildren<QTimer *>();
        output->applyOutputProfile(PlaybackProfile{}, QStringLiteral("hw:3"), -1, 0, 5000, true, true,
                                   QStringLiteral("alsa_card.a"));
        const auto waits = ownershipTimers(*output, before);
        QCOMPARE(waits.size(), 1);

        Track appended;
        appended.path = m_stateRoot.filePath(QStringLiteral("appended.wav"));
        QVERIFY(writeSilentWav(appended.path));
        if (edit == QStringLiteral("append")) {
            runtime.client()->player()->appendTracks({appended});
        } else {
            const auto reply = ipcRequest(core, QStringLiteral("enqueue"),
                {{QStringLiteral("paths"), QJsonArray{appended.path}}});
            QVERIFY(reply.value(QStringLiteral("ok")).toBool());
        }
        QVERIFY(runtime.drain());

        for (int tick = 0; tick < 11; ++tick)
            QVERIFY(QMetaObject::invokeMethod(waits.first(), "timeout", Qt::DirectConnection));
        QTRY_COMPARE_WITH_TIMEOUT(core.backend()->state(), PlaybackBackend::State::Playing, 2000);
        QCOMPARE(core.player()->currentTrack().path, track.path);
        QCOMPARE(core.player()->queue().size(), 2);
        core.backend()->stop();
    }

    void delayedRestoreBelongsToItsStart_data()
    {
        QTest::addColumn<QString>("action");
        QTest::newRow("manual next") << QStringLiteral("next");
        QTest::newRow("newer output change") << QStringLiteral("output");
        QTest::newRow("user seek") << QStringLiteral("seek");
        QTest::newRow("user pause") << QStringLiteral("pause");
    }
    void delayedRestoreBelongsToItsStart()
    {
        QFETCH(QString, action);
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        auto *output = core.outputController();
        QVector<Track> tracks;
        for (const char *name : {"first.wav", "second.wav"}) {
            Track track;
            track.path = m_stateRoot.filePath(QString::fromLatin1(name));
            track.durationMs = 20000;
            QVERIFY(writeSilentWav(track.path, 20));
            tracks.append(track);
        }
        core.player()->resetQueue(tracks, 0);
        output->applyOutputProfile(PlaybackProfile{}, {}, -1, 0, 5000, true, true, {});
        QTest::qWait(150);
        if (action == QStringLiteral("next")) {
            runtime.client()->player()->next();
        } else if (action == QStringLiteral("output")) {
            output->applyOutputProfile(PlaybackProfile{}, {}, -1, 0, 0, true, true, {});
        } else if (action == QStringLiteral("seek")) {
            runtime.client()->backend()->seek(1000);
        } else {
            runtime.client()->backend()->pause();
        }
        QVERIFY(runtime.drain());
        QTest::qWait(1000);
        if (action == QStringLiteral("next")) {
            QCOMPARE(core.player()->queueIndex(), 1);
            QVERIFY2(core.backend()->position() < 4000, qPrintable(QString::number(core.backend()->position())));
            QVERIFY(core.mpris()->positionUsec() < 4000000);
        } else if (action == QStringLiteral("pause")) {
            QCOMPARE(core.backend()->state(), PlaybackBackend::State::Paused);
            QVERIFY2(core.backend()->position() >= 4900, qPrintable(QString::number(core.backend()->position())));
        } else {
            QCOMPARE(core.player()->queueIndex(), 0);
            QVERIFY2(core.backend()->position() < 4000, qPrintable(QString::number(core.backend()->position())));
        }
        core.backend()->stop();
    }

    void stopAfterTriggerCancelsDelayedResume()
    {
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        auto windowOwner = runtime.makeWindow();
        auto &window = *windowOwner;
        Track track;
        track.path = m_stateRoot.filePath(QStringLiteral("resume-race.wav"));
        track.durationMs = 120000;
        QVERIFY(writeSilentWav(track.path));
        core.player()->resetQueue({track}, 0);
        QSignalSpy playEvents(core.playEventRecorder(), &PlayEventRecorder::playEventReady);
        core.outputController()->resumePlaybackAt(0, 5000, false, 100);
        QTRY_VERIFY(core.backend()->hasSource());
        core.backend()->stop();
        QVERIFY(runtime.drain());
        const QString sentinel = QStringLiteral("sentinel");
        QVERIFY(core.settings()->setSetting(QStringLiteral("playback.state"), sentinel));
        core.mpris()->setPositionMs(777);
        const auto elapsed = window.m_playerBar->m_elapsed->text();
        emit core.player()->stopAfterTriggered();
        QTest::qWait(150);
        QCOMPARE(core.mpris()->positionUsec(), qlonglong{777000});
        QCOMPARE(window.m_playerBar->m_elapsed->text(), elapsed);
        QCOMPARE(core.settings()->setting(QStringLiteral("playback.state")), sentinel);
        core.playEventRecorder()->flushSessionEnd();
        QCOMPARE(playEvents.count(), 0);
    }

    void manualStopRoutesDisarmStopAfter()
    {
        NavigationFixture runtime;
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        auto windowOwner = runtime.makeWindow();
        auto &window = *windowOwner;
        const auto arm = [&] {
            core.player()->armStopAfterCompletions(3);
            QCOMPARE(core.player()->stopAfterStatus().mode, PlayerCore::StopAfterMode::NaturalCompletions);
        };
        arm();
        emit core.mpris()->stopRequested();
        QCOMPARE(core.player()->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
        arm();
        emit window.m_playerBar->stopRequested();
        QVERIFY(runtime.drain());
        QCOMPARE(core.player()->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
        arm();
        QLocalSocket socket;
        socket.connectToServer(core.ipc()->serverPath());
        QVERIFY2(socket.waitForConnected(1000), qPrintable(socket.errorString()));
        socket.write(QJsonDocument(QJsonObject{{QStringLiteral("command"), QStringLiteral("stop")}}).toJson(QJsonDocument::Compact) + '\n');
        QVERIFY(socket.waitForBytesWritten(1000));
        QTRY_VERIFY_WITH_TIMEOUT(socket.bytesAvailable() > 0, 1000);
        const auto reply = QJsonDocument::fromJson(socket.readLine()).object();
        QVERIFY(reply.value(QStringLiteral("ok")).toBool());
        QCOMPARE(core.player()->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
        auto *tray = runtime.shell().findChild<QSystemTrayIcon *>();
        QVERIFY(tray != nullptr && tray->contextMenu() != nullptr);
        QAction *stop = nullptr;
        for (auto *action : tray->contextMenu()->actions())
            if (action->text() == QStringLiteral("Stop")) stop = action;
        QVERIFY(stop != nullptr);
        arm();
        stop->trigger();
        QVERIFY(runtime.drain());
        QCOMPARE(core.player()->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    }

    void extensionOutputSwitchSettlesAfterAsyncResolve()
    {
        FakeAudioGraph graph;
        graph.cards = {{42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A"), true, true}};

        DsdPlayback *backend = nullptr;
        NavigationFixture runtime([&backend] {
            backend = new DsdPlayback;
            return backend;
        });
        QVERIFY(runtime.start());
        QVERIFY(backend != nullptr);
        auto &core = runtime.core();
        auto *player = core.player();
        auto *output = core.outputController();

        DelayedExtensionResolver resolver;
        player->setMediaResolver(&resolver);
        const auto detachResolver = qScopeGuard([player] { player->setMediaResolver(nullptr); });

        QVector<PlaybackSessionEvent> sessionEvents;
        QObject sessionListener;
        connect(player, &PlayerCore::playbackSessionEvent, &sessionListener,
                [&sessionEvents](const PlaybackSessionEvent &ev) {
            sessionEvents.append(ev);
        });
        QSignalSpy resumed(output, &OutputController::playbackResumed);

        Track ext;
        ext.path = QStringLiteral("muzaiten-ext:example.svc/track-1");
        ext.title = QStringLiteral("Service Track");
        ext.extensionConnectionId = QStringLiteral("conn-1");
        ext.durationMs = 180000;

        player->resetQueue({ext}, 0);
        player->playAt(0);
        QTRY_COMPARE_WITH_TIMEOUT(backend->state(), PlaybackBackend::State::Playing, 3000);
        const QString sessionId = player->currentPlaybackSessionId();
        QVERIFY(!sessionId.isEmpty());

        // Advance playback to a known position before switching output profiles.
        backend->advancePosition(41960);
        QTest::qWait(40);
        backend->advancePosition(41980);
        QTest::qWait(40);
        backend->advancePosition(42000);
        QVERIFY(backend->seeks.isEmpty());

        // Force async revalidation whose resolve completes past the 600 ms settle delay.
        resolver.currentLeaseId = QStringLiteral("expired-lease");
        resolver.holdResolve = true;
        output->applyProfile(directProfile(QStringLiteral("alsa_card.a"), QStringLiteral("hw:3")));
        QVERIFY(output->m_profileResumePending);
        QCOMPARE(resolver.pending.size(), 1);
        QCOMPARE(resolver.pending.first().purpose, ResolvePurpose::Revalidate);

        // Waiting past the 600 ms settle delay while resolve is still in flight
        // must not prematurely seek, emit playbackResumed, or drop the pending resume.
        QTest::qWait(750);
        QCOMPARE(resumed.count(), 0);
        QVERIFY(backend->seeks.isEmpty());
        QVERIFY(output->m_profileResumePending);

        // Complete the async revalidation and advance slightly during the settle window
        // so any redundant second seek outside m_outputSwitch would trigger a spurious seeked.
        resolver.completeNext();
        QCOMPARE(backend->seeks, QVector<qint64>({42000}));
        QCOMPARE(backend->position(), qint64{42000});
        QTest::qWait(40);
        backend->advancePosition(42020);
        QTest::qWait(40);
        backend->advancePosition(42050);

        QTRY_COMPARE_WITH_TIMEOUT(resumed.count(), 1, 3000);
        QCOMPARE(resumed.first().at(0).value<Track>().path, ext.path);
        QCOMPARE(resumed.first().at(1).toLongLong(), qint64{42000});
        QCOMPARE(resumed.first().at(2).toBool(), true);
        QCOMPARE(output->m_profileResumePending, false);
        QCOMPARE(backend->seeks, QVector<qint64>({42000}));
        QVERIFY(backend->position() >= 42000);

        // Confirm no late second seek or duplicate playbackResumed arrives.
        QTest::qWait(700);
        QCOMPARE(resumed.count(), 1);
        QCOMPARE(backend->seeks, QVector<qint64>({42000}));
        QCOMPARE(player->currentPlaybackSessionId(), sessionId);

        int startedCount = 0;
        int seekedCount = 0;
        int endedCount = 0;
        for (const auto &ev : sessionEvents) {
            if (ev.kind == PlaybackSessionEvent::Kind::Started) ++startedCount;
            if (ev.kind == PlaybackSessionEvent::Kind::Seeked) ++seekedCount;
            if (ev.kind == PlaybackSessionEvent::Kind::Ended) ++endedCount;
        }
        QCOMPARE(startedCount, 1);
        QCOMPARE(seekedCount, 0);
        QCOMPARE(endedCount, 0);

        // Synchronous same-occurrence switch (valid handle) must also seek only once
        // and emit no spurious seeked event.
        QTest::qWait(40);
        backend->advancePosition(42070);
        resolver.holdResolve = false;
        output->applyProfile(PlaybackProfile{});
        QTRY_COMPARE_WITH_TIMEOUT(backend->seeks.size(), 2, 3000);
        QCOMPARE(backend->seeks.last(), qint64{42070});
        QTest::qWait(40);
        backend->advancePosition(42090);
        QTest::qWait(40);
        backend->advancePosition(42110);

        QTRY_COMPARE_WITH_TIMEOUT(resumed.count(), 2, 3000);
        QCOMPARE(backend->seeks, QVector<qint64>({42000, 42070}));
        QCOMPARE(player->currentPlaybackSessionId(), sessionId);
        for (const auto &ev : sessionEvents) {
            QVERIFY(ev.kind != PlaybackSessionEvent::Kind::Seeked);
            QVERIFY(ev.kind != PlaybackSessionEvent::Kind::Ended);
        }

        // Non-same-occurrence resume whose extension resolve completes past the
        // settle delay must still land at the saved position with a single seek.
        player->stop();
        backend->seeks.clear();
        sessionEvents.clear();
        resumed.clear();

        Track freshExt = ext;
        freshExt.queueOccurrenceId.clear();
        player->resetQueue({freshExt}, 0);
        resolver.holdResolve = true;
        output->resumePlaybackAt(0, 33000, true, 150);
        QCOMPARE(resolver.pending.size(), 1);
        QCOMPARE(resolver.pending.first().purpose, ResolvePurpose::Play);

        QTest::qWait(250);
        QCOMPARE(resumed.count(), 0);
        QVERIFY(backend->seeks.isEmpty());

        resolver.completeNext();
        QTRY_COMPARE_WITH_TIMEOUT(resumed.count(), 1, 3000);
        QCOMPARE(backend->seeks, QVector<qint64>({33000}));
        QCOMPARE(backend->position(), qint64{33000});
        QCOMPARE(resumed.first().at(1).toLongLong(), qint64{33000});
        QCOMPARE(resumed.first().at(2).toBool(), true);
        for (const auto &ev : sessionEvents) {
            QVERIFY(ev.kind != PlaybackSessionEvent::Kind::Seeked);
        }
        player->stop();
    }

private:
    QTemporaryDir m_stateRoot{outputStateTemplate()};
};

QTEST_MAIN(OutputNavigationTest)
#include "test_output_navigation.moc"
