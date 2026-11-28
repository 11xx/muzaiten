#include "StoreFixtureFile.h"
#include "core/Track.h"
#include "db/SettingsMirror.h"
#include "db/SettingsStore.h"
#include "db/WalCheckpointer.h"
#include "extensions/ExtensionHost.h"
#include "ui/trackinfo/TrackInfoPanel.h"

#include <QDir>
#include <QMainWindow>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>

#include <chrono>

using namespace std::chrono_literals;

class IdleTimersTest final : public QObject {
    Q_OBJECT

private slots:
    void walCheckpointerHasNoActiveTimerWhenIdle()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath(QStringLiteral("state.sqlite"));
        SettingsStore store(dbPath);
        QVERIFY(store.isOpen());
        QVERIFY(store.disableAutoCheckpoint());

        WalCheckpointer checkpointer(20ms);
        QVERIFY(checkpointer.watch(StoreFixtureFile::at(dbPath)));
        QVERIFY2(!checkpointer.isIdleTimerActiveForTest(), "clean WAL should not arm a repeating poll timer");

        // Write above idle threshold: watcher should arm, checkpoint, restart WAL, and disarm cleanly.
        for (int i = 0; i < WalCheckpointer::kIdleCheckpointFrames + 60; ++i) {
            QVERIFY(store.setSetting(QStringLiteral("k.%1").arg(i), QString::number(i)));
        }
        bool flushed = false;
        store.mirror()->flush(this, [&](bool) { flushed = true; });
        QVERIFY(QTest::qWaitFor([&] { return flushed; }, 10000));
        QVERIFY(QTest::qWaitFor([&] { return !checkpointer.isIdleTimerActiveForTest(); }, 5000));

        bool stopped = false;
        checkpointer.shutdown(this, [&] { stopped = true; });
        QVERIFY(QTest::qWaitFor([&] { return stopped; }, 5000));
        bool mirrorStopped = false;
        connect(store.mirror().get(), &SettingsMirror::stopped, this, [&] { mirrorStopped = true; });
        store.mirror()->stop();
        QVERIFY(QTest::qWaitFor([&] { return mirrorStopped; }, 5000));
    }

    void extensionHostMaintenanceStopsWhenIdle()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        SettingsStore settings(dir.filePath(QStringLiteral("state.sqlite")));
        QVERIFY(settings.isOpen());

        ExtensionHost::Paths paths;
        paths.manifestDirs = {dir.filePath(QStringLiteral("manifests"))};
        paths.dataRoot = dir.filePath(QStringLiteral("ext-data"));
        paths.stateRoot = dir.filePath(QStringLiteral("ext-state"));
        paths.cacheRoot = dir.filePath(QStringLiteral("ext-cache"));
        paths.outboxPath = dir.filePath(QStringLiteral("outbox.sqlite"));
        paths.profileRoot = dir.path();
        paths.configRoot = dir.filePath(QStringLiteral("config"));
        QDir().mkpath(paths.manifestDirs.first());

        ExtensionHost host(paths, settings, ExtensionHost::Timing{20, 100, 100, {}});
        QTest::qWait(80);
        QVERIFY2(!host.maintenanceTimerActiveForTest(),
                 "idle ExtensionHost with no running extensions or outbox backlog should not tick");

        bool stopped = false;
        host.shutdown(1000ms, [&](bool) { stopped = true; });
        QVERIFY(QTest::qWaitFor([&] { return stopped; }, 5000));
        bool mirrorStopped = false;
        connect(settings.mirror().get(), &SettingsMirror::stopped, this, [&] { mirrorStopped = true; });
        settings.mirror()->stop();
        QVERIFY(QTest::qWaitFor([&] { return mirrorStopped; }, 5000));
    }

    void trackInfoScrollTimerPausesWhenHiddenOrMinimized()
    {
        QMainWindow window;
        auto *panel = new TrackInfoPanel(&window);
        window.setCentralWidget(panel);
        window.resize(160, 200);

        Track track;
        track.path = QStringLiteral("/music/very-long-directory-name-for-scroll-testing/song.flac");
        track.filename = QStringLiteral("song.flac");
        track.title = QStringLiteral("An Extremely Long Track Title That Definitely Overflows A Narrow Sidebar Label");
        track.artistName = QStringLiteral("An Extremely Long Artist Name That Also Overflows Narrow Widths");
        track.albumTitle = QStringLiteral("An Extremely Long Album Name");
        panel->setTrack(track);

        const auto activeScrollTimers = [&] {
            int active = 0;
            for (QTimer *timer : panel->findChildren<QTimer *>()) {
                if (timer->interval() == 30 && timer->isActive()) ++active;
            }
            return active;
        };

        // Hidden before show(): zero active 30ms scroll timers.
        QCOMPARE(activeScrollTimers(), 0);

        window.show();
        QVERIFY(QTest::qWaitFor([&] { return activeScrollTimers() > 0; }, 2000));

        // Minimized: scroll timers must pause.
        window.setWindowState(window.windowState() | Qt::WindowMinimized);
        QCoreApplication::processEvents();
        QCOMPARE(activeScrollTimers(), 0);

        // Restored: scroll timers resume.
        window.setWindowState(window.windowState() & ~Qt::WindowMinimized);
        QCoreApplication::processEvents();
        QVERIFY(QTest::qWaitFor([&] { return activeScrollTimers() > 0; }, 2000));

        // Hidden: scroll timers stop again.
        window.hide();
        QCoreApplication::processEvents();
        QCOMPARE(activeScrollTimers(), 0);
    }
};

QTEST_MAIN(IdleTimersTest)
#include "test_idle_timers.moc"
