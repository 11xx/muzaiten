#include "db/SettingsMirror.h"
#include "db/SettingsStore.h"

#include <QEventLoop>
#include <QSignalSpy>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>

namespace {

QString readSettingFromSqlite(const QString &dbPath, const QString &key)
{
    const QString conn = QStringLiteral("verify-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    QString value;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
        db.setDatabaseName(dbPath);
        if (db.open()) {
            QSqlQuery q(db);
            q.prepare(QStringLiteral("SELECT value FROM settings WHERE key = ?"));
            q.addBindValue(key);
            if (q.exec() && q.next()) {
                value = q.value(0).toString();
            }
            db.close();
        }
    }
    QSqlDatabase::removeDatabase(conn);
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
    QObject::connect(mirror.get(), &SettingsMirror::stopped, &loop, &QEventLoop::quit);
    mirror->stop();
    loop.exec();
}

} // namespace

class SettingsMirrorTest final : public QObject {
    Q_OBJECT

private slots:
    void persistSettingDoesNotRevertWhenUnrelatedDebouncedWriteFollows();
    void newerSetSettingWinsOverInFlightPersistSetting();
};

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
