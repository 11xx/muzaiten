#include "core/QtEventLoopBridge.h"
#include "db/SettingsMirror.h"
#include "db/SettingsStore.h"
#include "db/SqlUtil.h"

#include <QEventLoop>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>

#include <sys/epoll.h>
#include <unistd.h>

namespace {

QString readSettingFromSqlite(const QString &dbPath, const QString &key)
{
    QString value;
    auto db = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(dbPath));
    if (db) {
        if (auto q = db->prepare("SELECT value FROM settings WHERE key = ?")) {
            SqlUtil::bindText(*q, 1, key);
            if (auto row = q->step(); row && *row) {
                value = SqlUtil::columnString(*q, 0);
            }
        }
    }
    return value;
}

bool flushMirror(const std::shared_ptr<SettingsMirror> &mirror)
{
    QEventLoop loop;
    bool ok = false;
    mirror->flush(&loop, [&](bool result) {
        ok = result;
        loop.quit();
    });
    loop.exec();
    return ok;
}

void stopMirror(const std::shared_ptr<SettingsMirror> &mirror)
{
    QEventLoop loop;
    auto conn = mirror->stopped.connectScoped([&loop] { loop.quit(); });
    mirror->stop();
    loop.exec();
}

} // namespace

class SettingsMirrorTest final : public QObject {
    Q_OBJECT

private slots:
    void qtEventLoopBridgeDrivesPostTimerAndFd();
    void persistSettingDoesNotRevertWhenUnrelatedDebouncedWriteFollows();
    void newerSetSettingWinsOverInFlightPersistSetting();
};

void SettingsMirrorTest::qtEventLoopBridgeDrivesPostTimerAndFd()
{
    auto &loop = muzaiten::core::currentOrQtBridgedEventLoop();
    QCOMPARE(muzaiten::native::EventLoop::current(), &loop);

    bool postedRan = false;
    loop.post([&postedRan] { postedRan = true; });
    QVERIFY(QTest::qWaitFor([&] { return postedRan; }, 2000));

    int timerTicks = 0;
    muzaiten::native::NativeTimer oneShot(loop);
    oneShot.setSingleShot(true);
    oneShot.onTimeout([&timerTicks] { ++timerTicks; });
    oneShot.start(25);
    QVERIFY(QTest::qWaitFor([&] { return timerTicks == 1; }, 2000));

    int repeatTicks = 0;
    muzaiten::native::NativeTimer repeating(loop);
    repeating.setSingleShot(false);
    repeating.onTimeout([&] {
        ++repeatTicks;
        if (repeatTicks >= 3) {
            repeating.stop();
        }
    });
    repeating.start(15);
    QVERIFY(QTest::qWaitFor([&] { return repeatTicks >= 3; }, 2000));

    int fds[2] = {-1, -1};
    QCOMPARE(::pipe(fds), 0);
    bool fdReadable = false;
    char received = 0;
    QVERIFY(loop.addFd(fds[0], EPOLLIN, [&](uint32_t) {
        if (::read(fds[0], &received, 1) == 1) {
            fdReadable = true;
        }
    }));
    const char payload = 'Z';
    QCOMPARE(::write(fds[1], &payload, 1), ssize_t(1));
    QVERIFY(QTest::qWaitFor([&] { return fdReadable; }, 2000));
    QCOMPARE(received, 'Z');
    QVERIFY(loop.removeFd(fds[0]));
    ::close(fds[0]);
    ::close(fds[1]);
}

void SettingsMirrorTest::persistSettingDoesNotRevertWhenUnrelatedDebouncedWriteFollows()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dbPath = temp.filePath(QStringLiteral("state.sqlite"));

    SettingsStore store(dbPath);
    QVERIFY(store.isOpen());
    const auto mirror = store.mirror();
    QVERIFY(mirror != nullptr);

    // Stage k=v1 in pending (debounced), then persistSetting(k, v2), then bump
    // global revision with an unrelated debounced edit setSetting(other, x).
    QVERIFY(mirror->setSetting(QStringLiteral("threshold"), QStringLiteral("v1")));

    bool persistDone = false;
    bool persistOk = false;
    QEventLoop persistLoop;
    mirror->persistSetting(QStringLiteral("threshold"), QStringLiteral("v2"), &persistLoop,
                           [&](bool ok, const QString &) {
                               persistDone = true;
                               persistOk = ok;
                               persistLoop.quit();
                           });

    QVERIFY(mirror->setSetting(QStringLiteral("unrelated"), QStringLiteral("x")));

    if (!persistDone) {
        persistLoop.exec();
    }
    QVERIFY(persistOk);
    QCOMPARE(mirror->setting(QStringLiteral("threshold")), QStringLiteral("v2"));

    // Flush the debounced pending map: stale v1 must NOT revert threshold on disk.
    QVERIFY(flushMirror(mirror));
    QCOMPARE(mirror->setting(QStringLiteral("threshold")), QStringLiteral("v2"));
    QCOMPARE(mirror->setting(QStringLiteral("unrelated")), QStringLiteral("x"));
    QCOMPARE(readSettingFromSqlite(dbPath, QStringLiteral("threshold")), QStringLiteral("v2"));
    QCOMPARE(readSettingFromSqlite(dbPath, QStringLiteral("unrelated")), QStringLiteral("x"));

    stopMirror(mirror);
}

void SettingsMirrorTest::newerSetSettingWinsOverInFlightPersistSetting()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dbPath = temp.filePath(QStringLiteral("state.sqlite"));

    SettingsStore store(dbPath);
    QVERIFY(store.isOpen());
    const auto mirror = store.mirror();
    QVERIFY(mirror != nullptr);

    bool persistDone = false;
    bool persistOk = false;
    QEventLoop persistLoop;
    mirror->persistSetting(QStringLiteral("threshold"), QStringLiteral("v2"), &persistLoop,
                           [&](bool ok, const QString &) {
                               persistDone = true;
                               persistOk = ok;
                               persistLoop.quit();
                           });

    // Immediately issue a newer setSetting on the same key while persistSetting is in flight.
    QVERIFY(mirror->setSetting(QStringLiteral("threshold"), QStringLiteral("v3")));

    if (!persistDone) {
        persistLoop.exec();
    }
    QVERIFY(persistOk);
    // In-memory state must keep newer v3, never clobbered back to v2.
    QCOMPARE(mirror->setting(QStringLiteral("threshold")), QStringLiteral("v3"));

    QVERIFY(flushMirror(mirror));
    QCOMPARE(mirror->setting(QStringLiteral("threshold")), QStringLiteral("v3"));
    QCOMPARE(readSettingFromSqlite(dbPath, QStringLiteral("threshold")), QStringLiteral("v3"));

    stopMirror(mirror);
}

QTEST_MAIN(SettingsMirrorTest)
#include "test_settings_mirror.moc"
